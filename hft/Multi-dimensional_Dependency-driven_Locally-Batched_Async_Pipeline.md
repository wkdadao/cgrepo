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

## 11. Correctness Invariants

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

## 12. Benchmark Plan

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

## 13. 总结

这个模型不是简单的 Thread Pool，也不是传统的每个 Stage 固定一个线程的 Pipeline。它是一种 **Multi-dimensional, Single-writer, Locally Batched, Dependency-driven Dataflow Architecture**：

- 不同维度独立 Sharding，但共享 Partition / Execution Pool；
- 同一个 Immutable Payload 多维路由；
- 真实依赖才建立 Edge / Join / Version Barrier；
- 通过 Local Cycle 自然收集输入、Dirty Calculation 和 Conflation；
- 使用其他 Ready Work 隐藏可避免的依赖等待；
- 通过 Deployment Configuration 调整 Fusion、Isolation 和资源配比。

**Partition by ownership, route by dimension, schedule by workload, synchronize by dependency.**

该设计的正确性基础是明确的状态所有权、事件顺序、版本语义和生命周期协议。性能收益取决于工作负载、合批合法性、依赖密度以及共享资源干扰；目前没有实测 Benchmark，也不能保证共享 Pipeline 在所有负载下延迟更低。
