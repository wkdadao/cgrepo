# Multi-dimensional, Dependency-driven, Locally Batched Asynchronous Pipeline

> 多维度共享 Partition、依赖驱动的异步计算与局部自然合批  
> Status: Architecture Proposal / Design Notes  
> Updated: 2026-12-02  
> Related: [Logical-Processor-Based, Deployment-Configurable Stage-Multiplexed Pipeline](Logical-Processor-Based_Deployment-Configurable_Stage-Multiplexed_Pipeline.md), [Lock-Free Memory Reclamation and Selective Replay Models](Lock-Free%20Memory%20Reclamation%20and%20Selective%20Replay%20Models.md)

## 1. 核心思想

**Global Asynchrony, Local Batching, Selective Synchronization.**

全局异步、局部合批、选择性同步。保留传统 Cycle-based Node Graph 的 Dirty Propagation 和 Conflation，但不要求整个 Graph 在同一个 Cycle 内完成。

- Dimension 定义业务计算与状态语义，不决定 Pipeline 数量。
- 每个 Dimension 独立定义 Partitioning Key；多个独立 Dimension 可以共享同一组 parallelIndex。
- 同一 immutable Data Payload 可按多个维度的 Key 路由到不同 Partition；同一目的地的路由可合并。
- Dependency Graph 决定真实的计算依赖；Pipeline 只是执行组织单位，不是全局一致性边界。
- Logical Processor（LP）与 Physical Executor 解耦，允许通过静态 Deployment Plan 调整资源分配。
- 每个 run() 有界地 Drain 输入、更新状态、执行 Ready Work；不因某个依赖未就绪而阻塞执行器。
- 对可合并的派生状态采用 Opportunistic Batching / Natural Conflation；不可丢弃的交易事件仍逐条执行必要状态转换。

- Subscription 使用 Cold-path Planning + Forward Control Event Propagation；运行时不需要反向业务 Pipeline。

本文是对前一份 Stage-Multiplexed Pipeline 设计的扩展，而不是替代。代码均为接口级 C++ 伪代码，性能数据为示例而非实测。

## 2. 逻辑模型和关键映射

| 概念 | 职责 |
| --- | --- |
| Dimension | 一类业务计算，例如 Instrument Position、Book Exposure、Client Skew |
| Dependency Graph | 描述计算间数据依赖以及 Join Semantics |
| State Shard | 某 Dimension 的一组 Key，具有唯一有效 Writer |
| Pipeline | 可组合的 Dimension / Stage 集合 |
| parallelIndex | Pipeline 内的逻辑执行 Lane，不是线程编号 |
| Logical Processor | 可调度的执行单元，可承载多个 Lane |
| Physical Executor | OS Thread，管理 Run Loop、CPU Affinity、Idle Strategy |

~~~text
(dimension, business_key) -> state_shard
(dimension, state_shard)  -> (pipeline, parallelIndex)
(pipeline, parallelIndex) -> logical_processor
logical_processor         -> physical_executor
physical_executor         -> CPU / NUMA
~~~

不同 Dimension 的同一个数字 index 只是共享执行位置，不意味着它们拥有相同的业务 Key 或 Version Space。

业务状态按 Dimension + Key 分区；物理资源按工作负载配置；同步仅由业务依赖决定。一个 Pipeline 可以有多个 Dimension，一个 LP 可以承载多个 Pipeline Lane。不存在必须一维度、一 Pipeline、一线程的关系。

## 3. 典型拓扑：D1、D2、D3

假设 D2 依赖 D1，D3 与 D1/D2 不存在业务计算依赖。

~~~text
                 Immutable Input Event
                    /          \
              route(D1)      route(D3)
                  |              |
          +----------------------------+
          | Pipeline A                 |
          | A[0] : D1 state + D3 state |
          | A[1] : D1 state + D3 state |
          | ...                        |
          +----------------------------+
                  |
                  | D1 result only
                  | repartition by D2 key
                  v
          +----------------------------+
          | Pipeline B                 |
          | B[0] : D2 state            |
          | B[1] : D2 state            |
          +----------------------------+
~~~

Pipeline A 中的每个 parallelIndex 可包含不同维度的 State Shard。D1 完成并生成有效输出后即可传播给 B，**不需要等待 D3，也不需要等待其他 A Lane**，除非 D2 自己确实依赖它们。

D3 不存在逻辑依赖，不代表不存在物理资源竞争。共用执行器时，D3 可能延迟 D1；另一方面，在 D3 运行期间 D1 的事件可以自然累积，减少后续重复计算。

更复杂的无环依赖图可先按拓扑层分组，再根据工作量、通信成本和 Critical Path 做 Fusion / Split。拓扑分层仅作为初始部署方案，不构成全局 Level Barrier。具有依赖的 Dimension 如果共置且顺序安全，也可以在同一个 LP 内执行。

## 4. Multi-dimensional Routing 与 Shared Payload

示例：一笔 Trade 同时影响按 Instrument 分区的 D1 和按 Book 分区的 D3。

~~~cpp
struct Task {
    const Trade* payload;       // immutable after publication
    uint64_t source_sequence;   // scoped to source + epoch
    uint64_t payload_id;        // includes generation or equivalent
    uint32_t dimension_mask;
};

void dispatch(const Trade* data, EventId id) {
    const auto i1 = dim1_partitioner(data->instrument);
    const auto i3 = dim3_partitioner(data->book);

    if (i1 == i3) {
        pipeline_a.push(i1, Task{data, id.seq, id.handle, DIM1 | DIM3});
    } else {
        pipeline_a.push(i1, Task{data, id.seq, id.handle, DIM1});
        pipeline_a.push(i3, Task{data, id.seq, id.handle, DIM3});
    }
}
~~~

同一个 Payload 只需构造一次。不同 index 可读取同一个 const pointer；同一 index 可使用 Dimension Mask 合并 Queue Entry。多个 Key 映射到同一 Dimension/Partition 时仍须保留全部目标 Key，不能仅凭一个 bit 推断所有操作。

对于 N 个独立 Dimension，每个 Dimension 有 K 个状态 Shard，独立执行池可能需要 N*K 个 LP；共享执行池可以把 N*K 个 Shard 映射到 K 个 LP（只是示例）。减少的是执行资源、调度和部分通道数量，并不消除状态数量或业务计算量，也不保证 K 个 LP 有足够容量。

### 4.1 SPSC channel contract

- 每条实际 SPSC 必须只有一个生产执行线程和一个消费执行线程。
- 多个 Producer 不能直接写同一 SPSC；可使用 per-producer lanes、Ingress Sequencer 或 MPSC。
- 固定部署下，可将同一 Executor 内多个 LP 的输出复用到该 Executor -> 目标 Executor 的 SPSC，并携带目标 LP / Lane。
- Same-thread 使用 Local Mailbox；仅在不越过已有事件、满足依赖且预算允许时 Inline RTC。
- Cross-process 传 Shared Memory Offset / Handle，而非假设不同地址空间中原始指针有效；跨机器传序列化数据。

### 4.2 Partial Fan-out

多个 Queue 的 push 不是原子操作。如果目标 A[0] 成功、A[2] 满了，不能直接丢弃剩余路由或重复发往已成功的目标。

需要明确策略：Producer-owned pending destination mask + retry、可靠 Journal + 重投去重，或者在适合的协议下预留容量。Fan-out 的业务原子可见性若为必要条件，需要另设事务/提交协议。不可在同一 Executor 内无限等待一个由该 Executor 消费的满 Queue。

## 5. Local Cycle：Natural Batching 与 Conflation

当 A[i] 正在执行 D3 时，D1 的新输入已经在 Queue 内累积。下一次调度 D1 时，先收集现有输入，再对每个 Dirty Key 进行一次派生计算。

~~~text
time ---------------------------------------------------------->

D1 arrivals:        e101   e102    e103    e104   e105
Executor A[i]:  [D1] [--------- D3 ---------] [Apply D1 batch][Calc D1][Publish]
Executor B[j]:  [other ready work.........................]          [Calc D2]
~~~

不设置人为 Batching Timer，也不为了凑批而等待。已有业务工作自然形成 Batch Accumulation Window。

### 5.1 两阶段执行

~~~cpp
bool PipelineA::run(size_t parallelIndex, Budget budget) {
    auto& ctx = contexts_[parallelIndex];

    // bounded, fair poll; obey ordering and event semantics
    bool work = drain_and_apply(ctx, budget.input);

    // Dirty keys ready for calculation, not every queued update
    work |= calculate_and_publish_ready(ctx.dim1, budget.dim1);
    work |= calculate_and_publish_ready(ctx.dim3, budget.dim3);

    // keep pending dirty keys / publications for next turn
    return work;
}
~~~

D1 处于 D1 -> D2 的 Critical Path，可在本例中优先计算和及时发布；D3 不必等待 B。对于多 Lane 同线程，调度可结合已有设计的 Downstream-first、Age Promotion 和 Bounded Fairness。具体优先级不是固定的行业规则。

Dirty Key 的状态和队列应由唯一 Owner 更新；计算前确定本地输入边界。尚未成功发布的输出不得被错误标为完成。预算用完后保留 Pending Work，下一次 run 继续。不支持合并的事件不得被 drain 阶段直接折叠为最后状态。

### 5.2 Apply 与 Calculate 分离

~~~text
Per-event:       apply -> calculate -> publish (repeat)
Conflated batch: apply -> apply -> apply -> calculate latest -> publish
~~~

如果 5 个事件影响同一 Key，假设每次 Apply = 100 ns，派生 Calculate = 2 us：

| 模式 | Apply | Calculate | 总 CPU Work |
| --- | ---: | ---: | ---: |
| Per-event | 0.5 us | 10 us | 10.5 us |
| Conflated | 0.5 us | 2 us | 2.5 us |

本例 CPU Work 下降约 76.2%，输出从 5 条变成 1 条；D2 也可能减少重复计算。这里不包含 Queue、等待、D3、发布和其他系统开销，不等价于端到端延迟改善 76.2%。

### 5.3 Conflation 合法性

| 数据 / 计算 | 策略 |
| --- | --- |
| 完整的最新价格 / 配置快照 | 在语义允许时 Latest-value Conflation |
| Order Book 增量、Fill、Bust、Correction | 必须可靠地应用必要的增量；不能简单丢中间事件 |
| Fair Value、派生 Quote、可重算 Risk Snapshot | 对同一 Dirty Key 合并派生计算 |
| EWMA、Rolling Volatility 等路径依赖状态 | 必须逐步更新必要状态，或用语义等价算法 / Snapshot |
| Check + Reserve / OMS / Order Side Effects | 保留必要顺序和每次业务决定 |

Conflation 的对象必须明确是 Input Event、State Transition 还是 Derived Calculation。三者不能混用。历史中间输出不再需要并不意味着历史输入可以丢失。

## 6. Dependency：不等待所有 Queue 都非空

当 B[j] 依赖多个 A[i] 时，应根据业务语义定义 Join Policy。

| Join Policy | Ready 条件 | 示例 |
| --- | --- | --- |
| AnyUpdate + Latest State | 任意相关状态更新且全部必要输入有效 | 常规 FX Pricing |
| Freshness-gated Latest | 依赖状态有效且未超过年龄 / Lag 阈值 | Quote Validity |
| Incremental Aggregation | 到达合法增量即可更新 | Book / Currency Exposure |
| Correlated Join | 指定 Request ID 的必要结果全部到齐 | Parallel Risk Check |
| Common Watermark | 同一 Ordering Domain 的完整前缀可用 | 精确 Diamond Dependency |
| Required Version Vector | 各来源满足规定版本及一致性条件 | 跨域因果依赖 |

不建议通用 AllUpdated Barrier。慢速 Config 或 Position 即使没有新更新，也可能仍然是正确有效的输入。多个 Queue 非空不代表是同一个业务请求；多个数据版本相等也不自动证明来自相同源或具有正确因果关系。

### 6.1 Latency Hiding

~~~text
B[j].run():
    poll bounded input queues
    update per-key local state and dependency progress
    for ready keys within work budget:
        calculate / publish
    leave non-ready keys pending
    return to executor
~~~

等待 D1 结果期间，B 可以处理其他 Ready Key，或共用 Executor 上其他 LP 的工作。这是 **Latency Hiding**：减少 CPU 空等和可避免的调度等待，而不是消除指定 D2 Calculation 的真实依赖时间。

如果同一 Shard 中前序交易事件尚未完成，不能通过处理后序事件来破坏必要顺序；只能调度其他独立 Key 或不冲突的计算。

## 7. Seq / Version / Watermark

| Metadata | Scope | 职责 |
| --- | --- | --- |
| Source Sequence | Source Stream + Epoch | 原始事件顺序与身份 |
| Transport Sequence / Position | Physical Channel + Epoch | 检测传输 Gap、Replay Cursor |
| Execution Sequence | LP / Lane | 记录本地执行顺序（需要时用于 Replay） |
| State Version | Dimension + Key / Shard | 标识状态或输出版本 |
| Completion Watermark | Dimension + Shard + Ordering Domain | 声明完整处理的前缀 |
| Dependency Version Vector | Calculation / Result | 记录真实输入版本与必要依赖 |
| Correlation ID | Business Request | 关联多分支结果 |
| Lifetime ACK | Payload / Channel | 声明 Consumer 已不再引用 Payload |

Pipeline A 可以有 D1 与 D3 各自的进度；不能用一个 A.completed_version 使 D1 人为等待 D3。每个 State Version 需要明确 Source / Epoch；独立的版本空间不能直接取 min/max。

### 7.1 Common Sequence + Completion Watermark

共同 Sequencer 产生 v101-v105。D1 的两个分支在部分版本没有输出变化：

| Version | Branch X | Branch Y |
| ---: | --- | --- |
| 101 | Data | Data |
| 102 | Data | No change |
| 103 | No change | Data |
| 104 | No change | No change |
| 105 | Data | Data |

Watermark 104 表示所有 <=104 的输入均已处理，其必要输出已成功发布，且未来不会再为该范围追加输出。它不是最后一次收到的数据版本，也不是简单的 max(seen_sequence)。

~~~text
X.data_version = 102; X.completed = 104
Y.data_version = 103; Y.completed = 104
safe_frontier = min(X.completed, Y.completed) = 104
~~~

如果 X102/Y103 确实是截至 104 的正确状态，D2 可在 104 计算。

对于 Selective Fan-out，需要明确告知未收到数据的相关分支已经越过该前缀（No-op / Watermark / 有等价保证的 Routing Protocol）。不相关的分支不应加入 Barrier。

推荐第一版使用 In-band Watermark，通过同一 FIFO Channel 在 Data 之后传播进度。Out-of-band Atomic Watermark 需要与实际 Published Queue Position 一致发布；Consumer 读取到 Watermark 不代表已消费完对应 Data。

### 7.2 Watermark 与独立 Conflation 的冲突

~~~text
X: publish X106 only, completed = 106
Y: publish Y105 only, completed = 105
min(completed) = 105
~~~

这不意味着 X105 仍可读取。若 X106 包含 v106 的变化，不能拿它冒充 As-of 105。

严格一致计算可使用共同 Epoch/Batch Boundary、必要版本保留、可重建增量或显式 Request Join。也可以在业务允许时采用真实的 Mixed-version Latest State。仅做 min(watermark) 不能解决历史版本可读性。

避免要求两个独立 Conflated Branch 恰好发布相同版本：如果一个只发布偶数版本，另一个只发布奇数版本，可能永远无法 Join。

### 7.3 Independent Sources / Version Vector

~~~cpp
struct InputVersion {
    uint64_t market_data;
    uint64_t position;
    uint64_t config;
};
~~~

例如当前状态 [108,207,12]，请求至少 [105,208,12]，Position 未就绪。按分量比较，仅在每一分量的 Source + Epoch 相同且允许更新状态代替目标状态时成立。

如果需要精确版本，则还需版本化 State Store；如果两分支共享原始 Source，必须验证相关依赖的 lineage，不能只比较各分支本地版本。Version Vector 描述实际依赖，并不自动保证一致的全局截面。

### 7.4 Correlated Join

同一 Order / Request ID 的 D1 分支结果全部到达后才能执行 D2，可采用预分配 Pending Join Ring、Expected Mask / Completed Mask 与 Slot Generation。处理超时、重复、迟到及失败分支，并定义最大 In-flight 数。

所有 Risk Check 成功不代表多个 Risk Reservation 已原子提交；共享硬额度仍需权威 Owner、可恢复 Reservation 协议或正确的额度分配方案。

## 8. 延迟、吞吐和调度取舍

对真正并行的 Fan-in，分支延迟包含各自 Queue Wait / Scheduling / Calculation：

~~~text
T_joined = max(T_branch_i) + T_join + T_downstream
~~~

共享 Executor 时分支不一定并行，必须按实际串行资源约束计算 Critical Path。假设两个独立节点的 CPU 计算分别为 a,b，跨核新增开销 H，理想并行相对串行有延迟收益的条件为 min(a,b) > H。

若每个独立分支超过某阈值的概率是 p，N 个分支至少一个超阈值的概率为 1-(1-p)^N。真实交易负载有相关 Burst 和共享资源，不能直接将此公式当成真实 p99.9 预测。

### 8.1 D3 的双重作用

| 情况 | 影响 |
| --- | --- |
| Low Load，D1 事件已到达但 D3 正在执行 | 增加 D1 等待，拖长 D1 -> D2 Critical Path |
| Burst，D1 多个事件命中同一可合并 Key | 自然合批，减少 D1/D2 计算和发布 |
| D3 重计算 / 长尾 / Hot Key | 可能产生 Head-of-line Blocking |
| B 有其他独立 Ready Work | 隐藏部分依赖等待，不会令缺失输入提前到达 |

独立 Pipeline 同样可以 Opportunistic Batching。共享资源不是合批的必要条件；其潜在额外收益来自更充分利用已有执行时间，而非人为制造等待。

### 8.2 调度原则

- Correctness / Dependency Readiness / Per-shard Order 优先。
- 对关键路径采用及时发布、Topology-aware / Downstream-first Scheduling，不能无限饿死其他工作。
- Bounded input drain、per-Lane work budget、Age-based promotion。
- 长任务拆为可安全续跑的小工作单元，或单独部署；非抢占式优先级不能中断已执行的长任务。
- Weighted mapping 根据 CPU Work、Hot Key、通信密度而非仅 Key 数量。
- Physical Fusion：同线程 Local Mailbox / 安全 RTC；对重任务和严格延迟隔离需求使用 Dedicated Executor。
- 不为提高 Batch Size 主动延迟已 Ready 的关键计算，除非业务明确接受固定 Batching Delay。

## 9. Data Lifetime / Backpressure / Recovery

### 9.1 Immutable Shared Payload

Producer 从预分配 Pool 获取对象，构造完成后 release-publish，Consumer acquire 后只读。可使用 Reverse SPSC ACK + Producer-owned Reclamation，避免多 Consumer 修改同一 Refcount Cache Line。

~~~text
Producer Pool -> payload X -> A[0], A[2]
A[0] releases all references -> ACK
A[2] releases all references -> ACK
Producer observes both ACKs -> reclaim X
~~~

Pending Mask 按实际成功/待完成路由管理；同一目的地多个操作必须全部完成才释放。如果 Consumer 继续把指针传给 B，必须转移/扩展 Lifetime Ownership 或复制输出，不能提前 ACK。ACK 需要防止重复、过期及 Pool Slot ABA（generation）。Consumer 故障时不能单凭超时回收仍可能被读取的内存，需明确停止/隔离/所有权回收协议。

Lifetime ACK、Completion Watermark、Durable Commit 是不同概念。

### 9.2 Backpressure

- Non-conflatable events：有界背压、可靠 Journal、明确 fail-closed，绝不静默丢弃必要状态转换。
- Conflatable latest states：允许有明确版本语义的 latest slot / overwrite；确保不丢 Dirty Notification。
- Slow Consumer：监控 Queue Age、Version Lag、Pool Occupancy；资源到达上限时按业务策略降级。
- 维护每条 Edge 的进度，不把无依赖的 Dimension 全部阻塞在一个共同 Barrier。但共享 Executor、Payload Pool 和 Queue 仍可能传播背压，需要容量隔离。

### 9.3 Replay / HA

每个 (Dimension, Shard) 使用独立 Recovery Boundary；优先恢复局部状态，不要求整个 Graph 暂停。

Pricing 可先恢复必要输入与路径依赖状态，再计算最新有效输出；交易状态需可靠应用所有必要事件，抑制历史 Side Effects，并对外部订单进行 Reconciliation。

从 Root Log Replay 不自动保证重现原有异步 Merge Order、Batch Boundaries 或业务决策。若要求精确复现，须记录影响结果的调度/批次边界、非确定性输入或权威结果。Intermediate Async Journal 可作为 Recovery Accelerator；它不等于 Durability。

HA 可按业务选择 Active-Active Derived State、Fenced Primary-Backup 或 Replicated State Machine。发生 Gap / stale / recovery 时，状态须携带 Validity、Epoch、Watermark，阻止不安全输出；不相关 Shard 尽可能继续运行。Recovery 资源须隔离，避免 Replay Storm。

## 10. Deployment Example

~~~yaml
pipelines:
  pipeline_a:
    parallelism: 4
    dimensions:
      - name: D1
        partition_by: instrument
        calculation: conflated_batch
      - name: D3
        partition_by: book
        calculation: conflated_batch
  pipeline_b:
    parallelism: 2
    dimensions:
      - name: D2
        partition_by: risk_factor
        dependencies:
          - D1
        join: incremental_or_latest  # example, choose per business invariant

deployment:
  E0: [A0, A1]
  E1: [A2, A3]
  E2: [B0, B1]
~~~

这是示例配置，不是固定线程数或已验证的风险业务语义。如果 D3 长尾影响 D1，可以将 D3 迁移至 Pipeline C，或隔离热点 Shard。第一版建议静态配置，重启生效。运行时迁移必须定义 Routing Epoch、Drain Boundary、State Transfer、Fencing 和 In-flight Message 处理。

## 11. Subscription-driven Execution：冷路径规划，正向订阅与取消订阅

### 11.1 设计约束与核心原则

本模型的业务 Pipeline **只支持正向传播**。Subscribe 和 Unsubscribe 均从 Ingress 进入，通过预规划的相关 Stage / Partition 向 Publisher 传播，不要求增加反向业务 Pipeline。

**Backward Planning, Forward Execution.**

- Cold Path 从目标订阅反向分析依赖，生成正向 Control Event Plan。
- Hot Path 不重新遍历依赖图，只由对应的 Single Writer 安装/移除 Demand、Route、初始化状态，并转发控制事件。
- 正常 Data Event 使用已编译的本地 Routing Table；订阅规划不进入每条行情的关键路径。
- 控制事件只经过相关 Dimension / Partition；D3 与 D1 共用 Pipeline A，不代表 D3 必须参与 D1 -> D2 的订阅。
- 不新增全局 Barrier；Fan-in 仅等待当前订阅所需的输入或关闭 Marker。
- 独立 ACK / Completion Channel 可以用于通知、资源回收，但不是反向业务 Pipeline，也不承担反向 Unsubscribe 的职责。

~~~text
Cold Path:
  Client Subscription Request
       -> Backward dependency analysis
       -> Compile immutable forward plan

Data Plane:
  Source / Ingress
       -> Pipeline A[D1, D3] (only relevant D1 shards)
       -> Pipeline B[D2]
       -> Publisher
       -> Client

  Data, Subscribe, Unsubscribe, Snapshot, Watermark:
       all propagate forward
~~~

订阅的基本假设是可共享的 Pricing / Derived State。权威 Order State、Trade Capture、Hard Risk Reservation、必要的 Market Data Book 等是否继续维护，由独立的业务需求决定，不能因 Client Demand 为零而自动停止。

### 11.2 三种 Graph 与 Cold-path Compilation

| Graph | 职责 |
| --- | --- |
| Business Dependency Graph | 定义可能存在的 Dimension / Key 依赖 |
| Active Subscription Graph | 当前实际生效或计划生效的需求及共享依赖 |
| Runtime Execution / Routing Graph | 已编译到具体 Pipeline、parallelIndex、Route 的执行关系 |

Cold Path 可以执行 HashMap / Graph Traversal、Key Expansion、Dependency Deduplication、Partition Mapping、Selective Fan-out、容量规划等操作。相同的中间计算应按完整业务语义的 State Key 共享，而不只是按 Instrument 共享：例如不同曲线、Pricing 参数、Client entitlement 或模型配置可能要求不同 State Key。

编译结果是有向无环 Plan（可能存在多个 Root、Fan-out、Fan-in），不是单个线性的 step_index。每个 Step 描述其本地操作、预期输入 Edge、后继 Step 与 Route。Plan 不包含可变业务状态。

~~~cpp
struct SubscriptionToken {
    uint64_t id;
    uint64_t generation;
};

struct SubscriptionStep {
    StepId id;
    PipelineId pipeline;
    uint32_t parallel_index;
    DimensionId dimension;
    StateKey key;

    DemandId demand;
    RouteId route;
    // Precompiled lists of incoming edges and successor steps.
    Span<const EdgeId> expected_inputs;
    Span<const StepId> successors;
};

struct SubscriptionPlan {
    SubscriptionToken token;
    uint64_t routing_epoch;
    PlanId id;
    Span<const SubscriptionStep> steps;
    Span<const StepId> roots;
};

enum class ControlKind {
    Subscribe, Unsubscribe
};

struct ControlEvent {
    ControlKind kind;
    SubscriptionToken token;
    uint64_t routing_epoch;
    PlanHandle plan;
    StepId step;
    EdgeId incoming_edge;
    OperationId operation_id;
};
~~~

上述为接口级伪代码。PlanHandle 需具有生命周期/Generation 保护；跨进程不能直接使用任意进程内指针。Plan 及其 Span 指向的存储在所有控制消息完成之前不可释放。

Cold Path 可以生成 Add/Remove Demand Delta，但其观察到的需求计数不一定是实际生效状态（可能存在在途 Subscribe）。是否激活/停止某个计算，最终由拥有该 State 的 Single Writer 根据实际 Demand 集合决定。

取消订阅优先复用已安装关系的 Plan / DemandId / RouteId；如果拓扑已改变，需要根据当前实际安装记录和 Routing Epoch 生成兼容的清理计划，不能盲目按新的拓扑删除旧关系。

### 11.3 Shared Demand、Route Reference 与 Subscription Lifecycle

例如 Client A、B 都需要 EUR/USD Fair Value：

~~~text
Market Data -> D1: shared Fair Value
                  |             |
                  v             v
              D2: A price   D2: B price
                  |             |
              Publisher A   Publisher B
~~~

区分三类状态：

| State | 职责 |
| --- | --- |
| Demand Set / Count | 当前有多少有效计算需求，是否需要维护某个派生 State |
| Route Owner Set / Count | 某个实际输出 Edge 是否仍被任何有效需求使用 |
| Subscription Lifecycle | 某个 SubscriptionToken 的初始化、激活、取消状态 |

优先使用可去重的稳定 DemandId / Route owner identity，计数由有效集合变化得出，不直接对每条收到的 Event ++/--。共享关系可按逻辑依赖 Edge 建模，并维护实际消费者的贡献；同一消费者通过 Diamond 到达同一共享节点时不能错误重复计数或提前删除。

| Transition | Local Action |
| --- | --- |
| Demand 0 -> 1 | Activate / initialize derived state |
| Demand N -> N+1 | Reuse active computation |
| Demand N -> N-1, N > 1 | Remove corresponding demand; keep shared calculation |
| Demand 1 -> 0 | Stop unnecessary calculation, subject to other business requirements |
| Route owners 1 -> 0 | Detach physical data route after defined output boundary |

**Demand Count 不为零不意味着可以停止 Unsubscribe 的控制传播。** 某个共享节点仍需计算，也必须沿该订阅的预编译控制路径通知其下游清理对应关系。

### 11.4 Forward Subscribe：Install、Snapshot、Ready、Publish

建议第一版使用 In-band Control Events，同一相关 Edge 上通过 FIFO 通道传输控制和数据。

每个本地 State Owner 收到 Subscribe：

1. 校验 Routing Epoch、Subscription Generation、OperationId，幂等安装本地 Demand / Route。
2. 在 Single Writer 的有序执行上下文中确定初始 State Version / Snapshot Boundary。
3. 先向下一 Step 发布 Subscribe / Prepare Marker，再发送该关系的 Initial Snapshot / Data；禁止新订阅的 Delta 越过它的初始化边界。
4. 若本地依赖尚未 Ready，保留 Initializing 状态，不阻塞 Executor；处理其他 Ready Work。
5. 依赖有效时计算并发送 Initial Result，携带必要的 Version / Validity；随后进入 Live。
6. Publisher 在当前 Generation 的必要依赖均 Ready 后才对 Client 发布。

~~~text
Per new logical edge:
  Subscribe(g)
    -> InitialSnapshot(g, version = V)
    -> Update(version > V)
    -> ...
~~~

对于已有共享 Data Edge，可能不需要重复复制整个 Snapshot。新 Demand 可以复用已验证的本地 State；若接收者未初始化，仍需明确的 Snapshot + Delta 或等价恢复协议。共享 Data 不必携带每个 Client 的 Generation，但订阅专属控制与输出必须可识别生命周期。

Snapshot 的获取、安装输出 Route 和确定发布顺序必须具有一致边界。例如从 V105 初始化时不能遗漏已发生的 V106。Queue Full 时保留 Pending Publication，不能让后续 Delta 先于 Snapshot；或者对允许 Latest-value 的完整状态使用有明确版本语义的合并协议。

外部 Source 如果需要动态市场订阅，先启动/复用 Source Subscription，等待有效 Snapshot / Recovery；不能把请求已发送等同于初始化完成。

多分支 Fan-in 可复用第 6、7 节的 Readiness Policy：Expected Input Mask、Ready Mask、Version Vector、Watermark、Freshness。只等待该订阅需要的边；Ready Mask 本身不保证业务版本一致。

### 11.5 Forward Unsubscribe：默认方案

**不引入反向业务流。** Unsubscribe 从相同 Ingress 按原有订阅的控制 Plan 正向传播。

~~~text
Cold Path
    -> Source: remove local demand
    -> Pipeline A: detach relevant demand / route
    -> Pipeline B: remove D2 subscription
    -> Publisher: close generation
    -> Completion notification
~~~

每个 Step 的基本动作：

1. 校验 Token / Routing Epoch；幂等移除该订阅贡献的 Demand 和 Route ownership。
2. 对已经不再需要的输出停止生成新数据；其他订阅共享的计算和 Route 继续运行。
3. 对该订阅相关的 Pending Output 执行明确的 Drain 或 Cancel 策略。
4. 按预编译的后继 Step 转发 Unsubscribe Marker，**独立于正常 Data Route 是否还存在**。
5. 在途引用释放之后才能回收本地对象。

~~~cpp
void on_unsubscribe(Context& ctx, const ControlEvent& ev) {
    if (!ctx.lifecycle.accept_unsubscribe(ev))
        return;  // Duplicate or obsolete operation; handle completion idempotently.

    ctx.demands.remove(ev);
    ctx.routes.remove_owner(ev);
    ctx.stop_calculation_if_unused(ev);

    // Persistent local pending work, not blocking the executor:
    // drain/cancel appropriate pending publications, then forward the
    // control marker using its compiled successor path.
    ctx.pending_controls.enqueue(ev);
}
~~~

这只是逻辑示意；真正实现必须保留已执行的本地状态变更及待转发进度，避免 Queue Full 或重投导致重复删除/丢失 Marker。预先捕获 Control Plan / successor routes，不能删除正常路由后再试图通过已删除的路由传播 Unsubscribe。

### 11.6 Unsubscribe 作为 Drain Marker / Fence

若业务需要 graceful drain，在同一 Edge 的有序发布中：

~~~text
... Data101(g), Data102(g), Data103(g)
    -> Unsubscribe(g, cut=103)
    -> no further subscription-specific data for g
~~~

成立的条件是：

- 上游已经停止为 g 创建新输出，并处理完此前可能产生 g 输出的计算、异步任务和 Pending Publication；
- 控制 Marker 和此前需交付的数据在同一个 FIFO 顺序中，或有等价的 Sequence Fence；
- 下游在宣布 Drain 完成前，已处理或按策略取消 Marker 之前的本地任务、Buffer 及派生输出；
- Marker 只覆盖其定义的 Edge / Generation，不能证明其他 Queue 已经 Drain；
- 如果物理 Data Edge 仍被其他订阅共享，它可以继续发送共享数据；禁止的是已关闭 g 的专属输出，而非整个共享流。

在多个 Producer 的 Fan-in，Unsubscribe 的完成是一个局部 Join，而不是收到任意一个 Marker 就完成。

~~~text
Root / Branch X -> ... -> Close(g, edge=X, cut=Xp) --+
                                                      +--> Join --> Publisher
Root / Branch Y -> ... -> Close(g, edge=Y, cut=Yp) --+
~~~

使用 Plan 中 Expected Edge Set / Completion Mask，记录各 Edge 的 cutoff position；每个 Edge 到达且本地处理满足截止边界，才能标记完成。第一个 Marker 可以使该订阅进入 Closing 状态；graceful drain 仍需保留其余必要状态直至所有相关边完成。Cancel 模式则可拒绝旧输出，但仍须处理在途引用与完成通知。

不需要在全系统引入公共 Sequence。如果要求所有独立 Root 在同一个业务时间截面取消，则需要额外一致性协议；各 Edge 的 FIFO Marker 不自动形成全局原子截止点。

### 11.7 Publisher Close 策略

| Policy | 行为 | Trade-off |
| --- | --- | --- |
| Full Forward Close（默认） | Unsubscribe 到达 Publisher 后关闭 g，按合同处理先前输出 | 简单、有序，但受各 Stage backlog 影响 |
| Publisher Fast Close + Forward Cleanup（可选） | Cold Path 经已有独立控制入口先关闭 Publisher 的 g；正常 Plan 仍正向清理 | 停止输出更快，但需要额外控制入口及明确 Generation/Fence |

当前假设业务 Pipeline 只支持正向，因此默认采用第一种。第二种只有在已有合适的 Publisher Control Channel 且业务确实要求快速停止时才考虑；不能假定框架已经支持。

区分本地 Publisher 不再 enqueue 新输出、Network Queue Drain、Client 可观察的 Unsubscribe ACK。若合同要求 ACK 后 Client 不再收到旧数据，需要传输协议提供有序 ACK/Data（或 Client Generation filtering / 等价机制）。无法撤回已在网络中传输的数据。

### 11.8 Generation、幂等性和生命周期

~~~text
Subscribe(id=7, gen=1)
Unsubscribe(id=7, gen=1)
Subscribe(id=7, gen=2)
Late Unsubscribe/Snapshot/Data(gen=1) -> must not affect gen=2
~~~

每个 State Owner 按具体 Token / Demand identity 操作。使用单调 Generation、OperationId 和必要的 Tombstone / High-watermark 防止旧事件重新激活已关闭订阅。重复事件不重复修改计数；如果首次处理已完成但 ACK 丢失，应支持幂等完成或重发尚未完成的转发。

Generation 不能替代 Routing Epoch 或 State Version。共享 State 的更新依旧使用自身 Version；不能因为 Client A 的旧 Generation 而丢弃 Client B 需要的共享行情。

~~~text
Requested -> Installing -> Initializing -> Active
                |              |            |
                +--------------+------------+
                               v
                            Closing
                               |
                   Local demand detached
                               |
                            Drained
                               |
                          Reclaimable
~~~

Unsubscribe 可以发生在 Installing / Initializing 期间；应记录取消意图，使迟到的 Snapshot、Subscribe 或 Ready 不会重新激活该 Generation。若控制操作部分安装后失败，Cold Path 可基于同一 Token 和实际已安装关系执行正向补偿清理。不要假设跨 Pipeline 的 Subscribe 是原子事务。

Logical Close、各 Step 的 Cleanup Complete、Publisher ACK、Memory Reclamation 分别定义。完成通知可以通过独立 ACK Channel、Reverse SPSC ACK 或其他现有机制返回 Planner，但无需反向传播业务控制事件。Plan、Route、Payload 和 State 的回收遵守第 9 节的 Lifetime Contract；超时本身不是释放仍被引用内存的依据。

Recovery 时需要定义 Subscription Desired State 的权威来源（例如 Session Registry / Journal / Client Resubscribe），以及重放或重建本地 Installed State 的规则。新 Routing Epoch 下重新初始化，禁止旧 Epoch 的控制或数据覆盖新状态。断线 Session 的清理同样可以生成正向 Unsubscribe Plan。

### 11.9 Natural Batching 与 Control Event Ordering

Subscription 也可利用 Local Cycle 减少计算：

~~~text
Data101 -> Subscribe A -> Data102 -> Subscribe B -> Data103
~~~

若订阅合同是 latest valid state，且 A/B 使用同一业务 State Key，Single Writer 可以按必要顺序应用输入与订阅变化，然后对该 Dirty Key 只计算一次，以 V103 分别初始化 A/B，不必每次 Subscribe 强制重算。

但不能把所有控制事件无条件移到所有 Data Event 之后或之前：

- 精确 Subscribe-as-of、完整事件订阅、严格 Unsubscribe Drain：控制事件是 Local Batch Boundary。
- 可以 Conflate 的是派生计算或明确可覆盖的完整状态，不是任意删除 Subscription Lifecycle Transition。
- Subscribe 后紧接 Unsubscribe，如果对外没有中间输出或确认义务，可按明确合同优化；否则需保留所要求的可观察事件。
- 无 Demand 时可跳过派生计算，但重用未持续维护的 State 前必须重新初始化或校验其有效性。

建议实现中将控制事件交给和业务 State 相同的 LP，以 bounded run() 执行。In-band 是默认；独立 Control Queue 只能在存在明确 Data Position / Sequence Fence 时保证跨通道顺序，不能靠控制优先级替代。

### 11.10 Hot Path Routing 与 Benchmark

~~~cpp
void on_data(const Data& data) {
    const auto& routes = local_routes.lookup(data.key);
    for (const auto& route : routes) {
        // Route contains target LP / parallelIndex / dimension mask.
        publish_or_record_pending(route, data);
    }
}
~~~

正常数据路径只读取 Single-writer-owned Routing Table，尽可能使用 Dense Key Index、预分配 Route List、合并相同目的地的 Dimension Mask。共享 Payload 的实际读者集合随路由变化时，必须在发布时确定该 Payload 的 Lifetime Ownership，而不是事后使用最新 Subscription Count 回收旧对象。

控制路径仍占用 Executor 和 Queue 资源。大量 Subscribe/Unsubscribe（开盘、Client 重连）需要预算、公平性、容量及失败策略，不应阻塞全部 Pricing。

建议额外验证：

| Scenario / Metric | Expected Property |
| --- | --- |
| 多 Client 共享一个 D1，逐个取消 | 最后一个真实 Demand 退出才停止计算；其他 Client 不受影响 |
| Diamond、多 Root 及不同 FIFO Edge | 不遗漏、不重复计算 Demand；完整 Drain 等待必要分支 |
| Subscribe during live burst | Snapshot-to-Live 无未解释 Gap，满足初始状态语义 |
| Unsubscribe + immediate resubscribe | 旧 Generation 不影响新 Generation |
| Queue Full / partial fan-out / duplicate control | 无静默丢失、重复计数或提前完成 |
| Cancel while initializing / recovering | 迟到的 Ready 不会复活订阅 |
| Subscription churn / slow consumer | bounded memory；正常 Pricing p99.9 可控 |
| Time to First Valid Quote | 请求到首次有效输出的延迟 |
| Time to Publisher Close / Cleanup Complete | 区分外部停止与内部清理 |
| Idle calculation count / routing fan-out | 验证 Demand-driven 实际减少的无效工作 |

**最终选择：Cold-path Subscription Planning + Forward Control Event Propagation + Local Demand Tracking。** 反向的是规划，不是运行时取消订阅；业务状态、订阅状态及本地路由仍归 Single Writer 管理。

## 12. Correctness Invariants

1. 每个权威 (Dimension, State Key) 任一时刻只有一个有效 Writer；多源输入的必要业务顺序由明确协议定义。
2. 路由不能静默遗漏、重复应用必要业务操作；重投需要可识别的 Event ID。
3. Immutable Payload 在最后一个读者释放前不得回收。
4. 每条物理 SPSC 严格满足单生产者、单消费者。
5. Watermark 只能在对应必要输出发布成功之后推进；未来不得出现已声明完成范围内的遗漏输出。
6. Join 仅使用业务允许的版本组合；精确 As-of 必须有真实可读取状态。
7. 未就绪任务不得阻塞整个共享 Executor；同一 Shard 的必要前序状态转换不可被越过。
8. Conflation 不破坏状态机语义、风险约束与必要 Side Effects。
9. 所有 Work Queue / Pending Join / Memory Pool / Replay Backlog 都需要有界容量及明确的过载策略。
10. Deployment 改变不得破坏业务不变量；若需要精确输出重现，还须固定或记录影响结果的 Batch / Ordering 行为。
11. Subscribe / Unsubscribe 均正向执行；本地 Demand / Route ownership 幂等更新，控制传播不能依赖已被删除的数据路由。
12. 新订阅在 Snapshot / Dependency Ready 后才能激活；旧 Generation 的消息不可改变新订阅。
13. Unsubscribe Marker 仅证明指定 Edge 的完成边界；Publisher Close、Fan-in Drain 与 Memory Reclamation 必须分别确认。

## 13. Benchmark Plan

对相同输入序列、业务正确性、硬件与 Core 预算，比较：

| Baseline | 目的 |
| --- | --- |
| Legacy Global Cycle Graph | 评估全局合批与同步成本 |
| Dimension-specific per-event Pipeline | 评估独立执行与最低空载响应 |
| Dimension-specific opportunistic batching | 分离合批收益与共享执行收益 |
| Shared Partition Pool + local batching | 验证共享维度、路由和自然合批 |
| Shared + Critical Path-aware scheduling | 评估长尾、隔离和公平性 |
| Fused / Dedicated hybrid | 找到延迟与吞吐的部署平衡点 |

场景：Idle/single event、稳定负载、Burst、相同 Key 高频更新、不同 Key 更新、D3 heavy/hot shard、D1 slow dependency、Queue Full、Consumer Crash、Replay/Catch-up。

重点指标：

| Metric | 含义 |
| --- | --- |
| End-to-end p50 / p99 / p99.9 / p99.99 | 从输入到有效业务输出；按 Dimension 和 Critical Path 分开 |
| Event age / State freshness | 防止通过合批掩盖过时数据 |
| Input-to-output mapping | 对被合并事件单独统计覆盖范围，不只测幸存输出 |
| Conflation ratio / Dirty keys per batch | Apply 数与实际派生计算数、同 Key 重复程度 |
| CPU work / useful output / throughput | 计算资源利用效率 |
| Queue wait / run gap / fan-in wait | 分离调度、传输与真实依赖延迟 |
| Queue depth / oldest age / watermark lag | 识别积压与迟滞 |
| Fan-out publications / ACK lag / Pool occupancy | 验证共享 Payload 及回收成本 |
| LLC miss / cache-to-cache / NUMA traffic | 确认共置、融合及指针共享收益 |
| Recovery amplification / time to safe trading | 评估故障后的真实可用性 |

用 Open-loop 输入或等效方法避免 Coordinated Omission；比较相同业务输出语义，不能把少算必要业务操作当作性能改善。

## 14. 总结

这个模型不是简单的 Thread Pool，也不是传统的每个 Stage 固定一个线程的 Pipeline。它是一种 **Multi-dimensional, Single-writer, Locally Batched, Dependency-driven Dataflow Architecture**：

- 不同维度独立 Sharding，但共享 Partition / Execution Pool；
- 同一个 Immutable Payload 多维路由；
- 真实依赖才建立 Edge / Join / Version Barrier；
- 通过 Local Cycle 自然收集输入、Dirty Calculation 和 Conflation；
- 使用其他 Ready Work 隐藏可避免的依赖等待；
- 通过 Deployment Configuration 调整 Fusion、Isolation 和资源配比；
- Cold Path 反向编译 Subscription Plan，Subscribe / Unsubscribe 均沿业务 Pipeline 正向执行；共享 Demand、Selective Routing 与局部初始化/Drain 减少无效计算。

**Partition by ownership, route by dimension, schedule by workload, synchronize by dependency.**

该设计的正确性基础是明确的状态所有权、事件顺序、版本语义和生命周期协议。性能收益取决于工作负载、合批合法性、依赖密度以及共享资源干扰；目前没有实测 Benchmark，也不能保证共享 Pipeline 在所有负载下延迟更低。
