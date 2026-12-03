# HFT High Availability: Active-Passive vs Aeron Cluster

## 1. 背景与结论

多个相同 binary 的实例竞争一个独占 port，成功者作为 Master 对外服务，其他实例作为 Slave 被动接收数据。这是轻量级 Active-Passive HA，而不是天然的分布式共识系统。

核心原则：**Use consensus where agreement is necessary, not merely where availability is necessary.**

权威事实、不可逆操作、已确认且不可丢失的业务历史，应有明确的 durable commit boundary。可重建的衍生状态、低延迟数据处理可优先采用轻量 HA。对内/对外不是严格划分标准：内部风险控制也可能具有合规影响，外部行情也可能只是衍生状态。

## 2. Port-based election

假设实例位于同一 network namespace，使用相同 TCP endpoint，独占 bind/listen，不启用允许共享监听的 SO_REUSEPORT 等机制。

```text
Process A -- bind/listen --> success --> Master
Process B -- bind/listen --> EADDRINUSE --> Slave
Process C -- bind/listen --> EADDRINUSE --> Slave
```

OS 作为共同仲裁者。Master 退出并释放所有相关 socket 引用后，其他实例可竞争接管。实际实现应检查 bind/listen 成功，区分 EADDRINUSE 和其他错误，考虑地址复用、继承 fd、连接残留及重试。

局限：
- 仅同一仲裁域内互斥；不同 host/network namespace 可各自绑定同一 port。
- Master hang 或 deadlock 不一定释放 port，需要 watchdog/supervisor。
- 获得 port 不代表状态最新、已恢复或能够安全提供服务。
- 独占监听 port 不自动隔离其他网络连接、数据库写入或外部订单操作。
- 同机实例不能抵御整机故障。

## 3. Aeron Cluster

Aeron Cluster 采用基于 Raft 的共识、Aeron Archive 日志及 replicated state machine。Leader 对输入排序，复制日志，按多数派记录进度推进 commit position，服务消费已提交日志。

```text
Client -> Leader ingress -> Ordered log
                              |     |
                           Follower B/C
                              |
                         Quorum commit
                              |
                    Deterministic service
                              |
                           Response
```

固定成员数 N 的多数派为 floor(N/2)+1。三个独立故障域的节点可以容忍一个节点失效（存活多数派可通信等前提下）。失去 quorum 时停止新提交。选举保护已提交历史，不保证所有未提交消息都被保留。

Archive recording position、commit position、service applied position 是不同概念。Quorum commit 不等于所有 follower 已应用，也不自动等于每个节点物理落盘；断电级 durability 取决于同步配置、存储和故障模型。

## 4. 对比

| 特性 | Port-based Active-Passive | Aeron Cluster |
|---|---|---|
| 仲裁 | OS 独占资源 | Raft-based quorum |
| 范围 | 单一仲裁域 | 多节点 |
| 正常路径 | 可无需等待 standby | 受 quorum commit 约束 |
| 复制内容 | 输入、状态或日志，自行设计 | 有序日志 |
| Commit guarantee | 取决于实现 | 保护已提交日志，受故障模型约束 |
| Recovery | 自行设计 | Snapshot + Log Replay |
| 故障接管 | 竞争 port | 选举及日志恢复 |
| 网络分区 | 无内建分布式保护 | 多数派可继续提交 |
| 外部 side effect | 需要 fencing | 同样需要 fencing |

Active-Passive 描述角色/部署模式；Raft 描述一致性协议，两者并非互斥。Cluster 本身也可以只让 Leader 对外产生输出。

## 5. 三种复制模式

### Input replication
Master 和 Slave 独立订阅同一 upstream，并执行相同逻辑；只有 Master 发布。适合可重建状态。前提是输入完整、顺序适当且计算确定性足够。

### State replication
Master 执行逻辑，Slave 应用 state delta/snapshot。需要 version、完整性校验、gap recovery 和一致性检查点。

### Replicated state machine
所有成员按共同 committed log 执行确定性业务逻辑。Aeron Cluster 属于此类。

目前尚不知道实际 Slave 是独立订阅 upstream、执行完整逻辑，还是接收 Master state delta；也未确认部署是否同机，因此不能推断实际系统的 RPO/RTO。

## 6. 多 Source 与 async_run Pipeline

同样的输入不意味着同样的处理顺序。

初始 exposure=7M，limit=10M：
- X1: Reserve(2M)
- Y1: UpdateLimit(8M)

Master 先 X1 再 Y1，可能得到 exposure=9M；Slave 先 Y1 再 X1，则拒绝 reservation，exposure=7M。假设降低 limit 不撤销已有 reservation。

每个 source seq 连续并不能定义跨 source 的顺序。非交换操作需要共同 ordering/commit rule。即便入口有全局序列，多线程 async_run 的结果提交顺序仍可能不确定。

建议：
- 每个逻辑状态由 single writer 持有，按业务 key 分片。
- 独立维度并行，依赖维度显式等待相应 version/watermark。
- 对非交换操作建立确定性提交顺序，不能仅依赖完成时间。
- Timer、随机数、外部 RPC 结果等非确定性输入应记录或通过统一输入流引入。
- Snapshot 必须与 applied log position 或一致的 source watermark 对应。
- 多 shard 有全局约束时使用 reservation/coordinator，或可证明安全的 quota allocation；单 shard single writer 并不能自动保护跨 shard 不变量。

## 7. Commit、ACK 与故障

异步复制案例：
1. Master Apply command 100。
2. Master 返回 success。
3. Master crash，Slave 尚未获得 command 100。
4. Slave 接管，已确认状态可能丢失。

如果有独立可靠且可重放的权威日志，或者 ACK 前完成必要的同步复制，则可避免该故障窗口（在定义的故障模型内）。

需要明确 ACK 的语义：received / accepted / committed / applied / externally executed。Client timeout 不表示操作未发生，重试必须采用稳定 transaction ID，恢复 dedup state。

Aeron Cluster 保护共同提交的日志，但不能自动保证外部 exchange 订单只执行一次。应使用 session ownership、epoch/fencing、稳定业务 ID、查询与 reconciliation；外部系统不支持 fencing token 时需在实际发送边界采用可强制执行的隔离措施。

## 8. Failover state machine

```mermaid
stateDiagram-v2
    [*] --> Standby
    Standby --> Promoting: Acquire ownership
    Promoting --> Recovering: Validate checkpoint
    Recovering --> Active: Catch up and fence old owner
    Recovering --> Standby: Promotion failed
    Active --> Standby: Demotion and release
    Active --> [*]: Crash
```

Port acquired != Ready to serve。

接管前应验证状态完整性、session/epoch、权威日志的 committed watermark，并确保旧 owner 不再产生冲突的外部操作。若无法确认状态，应拒绝关键操作而非盲目恢复服务。

## 9. 如何选择：Fact / Intent / Derived State

| 数据类型 | 示例 | 要求 |
|---|---|---|
| Fact | Fill, Trade Booking, Order Accepted | 已发生事实不能丢失，支持审计与恢复 |
| Intent | New Order, Cancel Request | 时效性、幂等、执行结果确认 |
| Derived State | Indicative Price, PnL, Exposure | 输入完整、版本正确、可重建、时效性 |

Derived State 不代表可以提供错误信息：例如实时风控用于拦截订单时，必须 fail closed 或采用保守策略；可执行报价及审计记录可能构成业务承诺，需另行保证。

| 组件 | 候选架构 |
|---|---|
| Market Data / Pricing | Active-Passive + sequenced input + replay/snapshot |
| Price Distribution | Active-Passive + freshness/version |
| Strategy | Active-Passive + durable intent journal（按业务需要） |
| OMS / Trade Booking | Cluster 或可靠事务存储 |
| Position / PnL | 取决于是否为 system of record；可靠事件源可支持重建 |
| Pre-trade Risk Reservation | Single writer + durable state / quota / consensus |
| Real-time Risk Calculation | Active-Passive + replay + validity checks |
| Global Risk Quota | Consensus 或可靠事务机制 |
| Exchange Gateway | Active-Passive + session journal + fencing |
| Matching Engine | Replicated state machine 或等价可靠排序提交机制 |
| Regulatory Reporting | Durable audit log/database + reconciliation |

以上是设计候选，不是行业统一要求或性能实测。

## 10. Hybrid Architecture 与 Consensus Boundary

```mermaid
flowchart TD
    A[Market Data] --> B[Pricing]
    B --> C[Strategy]
    C --> D[Order Intent]
    D --> E[Authoritative commit boundary]
    E --> F[Execution Gateway with fencing]
    F --> G[Exchange]
    G --> H[Execution Facts and reconciliation]
    H --> E
```

低延迟 data plane 使用本地状态、SPSC/Aeron IPC、single writer 和 lightweight HA。
需要 agreement 的部分才放入 consensus plane，例如 ownership epoch、全局额度、关键配置及权威交易记录。

不必让每次行情、定价都经过 Raft。对于可加风险额度，可预分配 quota，保证 sum(quota_i) <= globalLimit 且各实例 used_i + reserved_i <= quota_i。额度迁移与故障恢复必须防止重复使用。非线性风险不能直接套用此模型。

Consensus boundary 不是固定在下单前的某个位置，应根据外部副作用、RPO、审计和 ACK 合约设计。若异步记录不满足业务故障模型，不能以延迟为由省略必要的同步提交。

## 11. 三个层次

1. Active-Passive + Input Replication：可重建的定价、行情。
2. Active-Passive + Durable Journal + Replay + Fencing：需要保留历史及隔离外部副作用的服务。
3. Quorum Consensus + Replicated State Machine：需要跨故障域共同确认提交历史的服务。

不是等级越高越好，而是保证与业务约束匹配。

## 12. 性能与正确性

轻量 HA 的正常路径可以只有 receive + compute + publish；Cluster 包含 ingress、quorum replication/commit、apply、egress。实际延迟依赖网络、批处理、Archive 配置、负载等，必须测 p50/p99/p99.9 和故障期间延迟，不能从架构直接推导具体微秒数。

Consistency != Correctness != Compliance。

所有 replica 可以一致地执行错误代码；共识也不能自动保证外部 exactly-once、审计完整性或监管合规。仍需业务 invariant、validation、reconciliation、audit trail、访问控制与故障演练。

## 13. Design review checklist

- [ ] 哪个组件拥有 authoritative state？是否有其他可靠 system of record？
- [ ] 什么是 commit/ACK boundary？已确认操作能否在指定故障后恢复？
- [ ] RPO/RTO 与故障模型是什么：process crash、host loss、power loss、partition？
- [ ] Slave 是否持续处理相同输入？跨 source ordering 是否一致？
- [ ] Promotion 是否检查 applied watermark、ownership 和 fencing？
- [ ] Master hang、socket 泄漏、重复连接如何处理？
- [ ] Client reconnect、retry、dedup 和 reconciliation 如何实现？
- [ ] Snapshot 与日志位置是否一致？replay 到 live 如何切换？
- [ ] 哪些全局约束可通过 partition/quota 消除同步竞争？
- [ ] 是否对 stale/invalid derived state 实施 fail-safe 策略？
- [ ] 是否测试 crash-before/after ACK、network partition、双主与 replay 重复？

## 14. Interview answer

> Port-based active-passive uses the operating system as a local arbiter for service ownership. It is lightweight and can keep replication off the critical path, but its consistency and recovery guarantees depend on the implementation. Aeron Cluster establishes consensus on an ordered replicated log and protects committed history under its failure model. I would use lightweight HA for reconstructible latency-sensitive state and reserve consensus or equivalent durable transaction mechanisms for authoritative state that requires agreement. External side effects still require fencing and idempotency.

## 15. Follower implementation: state transitions vs side effects

Aeron Cluster 的 Leader/Follower 运行相同 ClusteredService，消费已提交日志。执行到同一 log position 时，业务状态应等价。Follower 并非功能被削减的 Leader，而是完整状态机，但没有未经协调执行外部业务操作的权限。

Aeron Java ClientSession.offer() 在 Follower 上模拟成功（MOCKED_OFFER），不真正发送 client egress。不要用真实 offer position 或本地发送结果改变复制状态。普通 socket、数据库写入、外部 Risk RPC 不受此机制自动保护。

定义确定性转换 F(state, committedCommand) -> (newState, effectIntents)。所有副本生成相同的 state 和 effect intent；只有获得有效 ownership 的 executor 执行 effect。Role change 仅控制本地资源及输出权限，不直接改变 replicated business state。

```mermaid
flowchart TD
    A[Committed command] --> B[Deterministic state machine]
    B --> C[Replicated business state]
    B --> D[Replicated pending outbox]
    D --> E[Fenced effect executor]
    E --> F[External service]
    F --> G[Result enters authoritative log]
    G --> B
```

对于 indicative price 等可覆盖的输出，可以采用 role-aware publisher / null publisher。对于订单、booking、risk reservation 等关键副作用，采用 durable intent + fenced executor + result feedback。

仅检查 isLeader() 不足以防止旧 Leader 在 pause 后继续发单。Fencing 必须在真正执行边界被强制实施，epoch 必须来自可信仲裁者。若外部系统不支持 token，则需要独占 session、连接隔离或等效措施。

故障窗口：
- Intent 已提交、尚未执行：接管后恢复 pending intent。
- 外部操作已执行、结果尚未记录：状态未知，查询或使用稳定 ID 幂等重试，不盲目重发。
- Result 已提交：所有副本应用相同结果，完成 pending intent。

Outbox 保护操作意图，不自动提供外部 exactly-once。恢复时应保留 dedup state、pending RPC、pending timer、pending output 与业务状态的同一一致性检查点。

## 16. Local Timer vs Cluster Timer

Local timer 可以用于监控、性能统计、网络 timeout、资源清理和受控 adapter retry，但不能独立决定复制业务状态。PTP 同步不保证不同节点的 timer 与业务消息执行顺序一致。

Aeron Cluster timer 的基本流程：
1. 所有 ClusteredService 在处理共同输入时，使用相同 correlation ID 和 cluster timestamp 推导 deadline，并调用 scheduleTimer；取消同理。
2. 各服务通过本地 IPC 向本地 Consensus Module 注册。注册由已提交输入确定性推导，通常不需要独立一次 quorum commit。
3. Leader 的 Consensus Module 主动轮询业务 timer，产生 timer expiration log event。
4. Timer event 经提交后，所有副本通过 onTimerEvent 按共同顺序处理。
5. Failover 时恢复 pending timer，新的 Leader 继续负责到期事件。Consensus Module snapshot 与 replay 支持 timer 恢复。

```java
// Conceptual example; assumes milliseconds as cluster time unit.
long deadline = timestamp + 5000;
while (!cluster.scheduleTimer(timerId, deadline)) {
    cluster.idleStrategy().idle();
}
// All replicas call this; do not guard registration with isLeader().
```

Timer 不是硬实时保证；backpressure、election、积压可造成延迟。取消与到期之间可能竞争，callback 必须校验当前业务状态及 timer identity/generation。不要在不允许调度的 lifecycle callback 中注册。订单 timeout 不等于外部交易失败，也不意味着可直接释放风险额度。

## 17. External Risk Checker integration

如果 Leader/Follower 分别调用远程 Risk Checker，即使只读 RPC 也可能得到不同版本、不同 timeout 或不同 decision；CheckAndReserve 还可能重复预占。

| 方案 | 流程 | Trade-off |
|---|---|---|
| External adapter | Commit order intent -> RPC -> commit result | 两个提交边界及 RPC；模块独立 |
| Embedded risk | 同一状态机内 check/reserve/OMS update | 减少协调；状态和部署耦合 |
| Replicated risk data + quota | 风险更新进入共同日志，本地检查和预占独占额度 | 快速；需要安全额度迁移及 freshness |
| Risk before OMS | 权威 risk service 预占，再提交带 token 的 order | 简化 OMS；存在 orphan reservation 窗口 |

第一种方案中，所有副本先建立 PENDING_RISK 和 pending request；受控 adapter 执行 RPC；RiskCheckResult 通过 cluster ingress 进入共同日志，所有副本应用相同 decision。不能让 Leader 根据私有 RPC response 直接修改业务状态。

```mermaid
stateDiagram-v2
    [*] --> PendingRisk
    PendingRisk --> Accepted: Committed acceptance
    PendingRisk --> Rejected: Committed rejection
    PendingRisk --> Unknown: Committed timeout
    Unknown --> Accepted: Confirm reservation and order still valid
    Unknown --> Rejected: Confirm no reservation
    Unknown --> Cancelled: Release confirmed
```

Timeout 可能是 reservation 成功但 response 丢失。使用稳定 request ID、查询 reservation、幂等 release，并记录反馈。迟到 accepted result 不能简单丢弃；若订单已终止，需要恢复或释放对应额度。Reservation token 必须绑定订单、账户、数量、有效状态及身份。

复制风险 read model 不等于拥有 reservation authority。两个独立 OMS 都看到 3M available 并各预占 2M，会突破全局限制。可加性额度可用 escrow/quota；复杂风险需其他一致性机制。

## 18. Active-Passive + Fast Replay: RPO vs RTO

RPO 是允许的数据损失目标，RTO 是允许的恢复时间目标。Fast replay 主要降低 RTO；权威日志可靠性决定 RPO。

假设 master 已确认 1,000,000 条，可靠日志完整保存，而 passive 只应用 990,000 条：可以恢复全部已确认历史，只需补齐 10,000 条。如果唯一可恢复日志只到 999,000，且 master 日志永久丢失，则再快的 replay 也不能恢复后 1,000 条。

持续有 live input 时，理想 catch-up time = backlog / (replay rate - live rate)，要求 replay rate > live rate。该估算不含检测故障、选举、加载 snapshot、fencing 和 client reconnect。

Active-Passive 可以具有与 Aeron Cluster 等价的业务恢复保证，前提是权威历史、commit semantics、可靠存储、故障域、ownership/fencing、确定性恢复等满足相同故障模型。不能仅凭快速 replay 声称 RPO=0。

如果 upstream 已经提供可靠有序日志，业务服务不一定需要再执行一次 Raft。可采用 shared authoritative sequencer + 多个 Active-Passive consumer；新的业务决定仍需要提交为权威事件。共享输入本身不解决跨服务事务。

## 19. Master-driven event journal

Master 将全部影响恢复的输入与非确定性事件记录到有序 journal，Slave replay，而不是重复执行外部 RPC、历史 timer 或外部订单操作。

| Event | 示例 |
|---|---|
| Input | NewOrder, MarketData, ConfigUpdate |
| Timer lifecycle | Schedule, Cancel, Expire |
| RPC lifecycle | Request intent, Result |
| Decision / state delta | RiskDecision, OrderAccepted |
| Output intent | SendOrderIntent |
| External confirmation | ExecutionReport |
| Ownership | EpochChange |

可以选择 input logging（要求确定性逻辑）、decision logging 或 state-delta logging（要求决策/变化足以完整恢复状态）。不要同时重新计算并重复应用同一状态变化。多 pipeline 完成顺序如果影响权威状态，应记录权威提交顺序。

关键 output 应先 durable commit intent，再执行外部操作（WAL），再记录结果。发送后才写日志会留下无法追踪副作用的窗口；WAL 也不能消除 send 后、确认前的未知结果窗口。

建议区分以下 progress：
- masterLogSeq：已追加日志的最高连续位置。
- recoverableCommitSeq：在指定故障模型下可恢复的权威提交位置。
- slaveAppliedSeq：Slave 已应用的位置。
- acknowledgedSeq：已向客户端确认的连续位置（如果 ACK 可乱序，应记录对应请求集合，而非仅用标量）。

若 slave 只应用 committed log，则 slaveAppliedSeq <= recoverableCommitSeq <= masterLogSeq。已确认操作全部受 recoverable commit 保护时，才能对这些操作承诺零数据损失。异步复制的潜在损失窗口约为 event rate × replication lag（恒定速率及主日志不可恢复的简化假设，不是严格上界）。

Slave promotion 前需恢复 BusinessState、PendingTimers、PendingRPC、PendingEffects、DeduplicationState、AppliedPosition。Replay 期间不执行历史副作用；新 Master 接管 pending work 时先取得有效 fencing 权限并处理未知结果。

不是所有行情、indicative price、metric 都需要同步持久化；但影响权威决定的相关输入、版本或决定必须可恢复。可靠复制权威历史，异步重建其余状态。

## 20. LP Trading Flow: Single Authoritative Commit Point

### 已知业务描述

LP client 发送 FIX 35=D（NewOrderSingle），Gateway 转发到 Trade Capture，Trade Capture 将交易提交到 DB，再返回业务结果。故障时 client 可能超时，使用 35=H（OrderStatusRequest）查询数据库中的订单状态。正常回复通常为 35=8（ExecutionReport），具体 FIX profile 由双方约定。

这是一种 Single Authoritative Commit Point + Client-driven Outcome Recovery，也体现 End-to-End Reliability、Single Source of Truth、Minimal Consistency Boundary。

```mermaid
sequenceDiagram
    participant C as Client
    participant G as FIX Gateway
    participant T as Trade Capture
    participant D as Authoritative DB
    C->>G: 35=D
    G->>T: Order request
    T->>D: Atomic trade transaction
    D-->>T: Commit success
    T-->>G: Trade result
    G-->>C: 35=8
    Note over C,D: If response missing, outcome is unknown
    C->>G: 35=H
    G->>T: Status query
    T->>D: Read authoritative status
    D-->>T: Order/trade state
    T-->>C: Order status via gateway
```

假设 DB commit 是 LP 客户成交的唯一权威决定点，之前没有不可逆的客户成交，最终成交确认仅在可靠提交之后产生。在满足适当隔离、唯一性、读取语义的条件下，该 commit 可以作为业务操作的 linearization point。

| Failure | Client observation | Recovery |
|---|---|---|
| Before commit | Timeout | Query; original request may still be in flight |
| During commit | Timeout / unknown outcome | Query authoritative DB; handle ambiguous commit |
| After commit before reply | Timeout | Query committed trade |
| Lost execution report | Timeout | Status query / FIX session recovery |

35=2 ResendRequest 恢复 FIX session messages；35=H 恢复 application order status，不一定重建原始 execution report 的所有细节，也不替代协议约定的 session recovery、审计或成交明细恢复。

### Not Found is not a final rejection

Client timeout 后查询 DB 未找到记录，只能说明查询时未观察到记录，不能证明原请求永远不会提交。可能仍在 queue、处理中、事务未完成，或查询副本落后。

必须区分 Unknown / Pending / Filled / Rejected / Definitively Not Executed。最终未成交需要权威终止机制，例如交易提交时强制有效期约束，或与成交竞争同一原子业务身份的 durable rejection/tombstone。仅客户端本地 timeout 不能阻止晚到成交。

### Idempotency and duplicate commit

以稳定业务订单 ID 约束重复请求。数据库 unique constraint 可作为最终重复成交仲裁者，例如 (client identity, business scope, ClOrdID)，实际 scope 按 FIX bilateral contract 定义。

Order/trade record 和必要的去重状态应在同一事务中提交。相同 ID 不同订单内容应视为冲突而非盲目返回成功。重复提交应恢复已存在的结果。Read replica 必须满足所需一致性；必要时读取权威节点。

### Risk reservation is a separate stateful operation

客户成交只有一个 DB commit，不代表整个 flow 没有其他状态改变。Risk check/reserve/commit/rollback RPC 可能存在独立状态。

| DB authoritative outcome | Reservation recovery |
|---|---|
| Trade committed | Idempotently commit reservation / reconcile exposure |
| Definitively not executed | Idempotently release reservation |
| Unknown | Preserve or conservatively account for reservation and investigate |

风险预占成功、DB 失败可能产生 orphan reservation；DB 成功、risk commit RPC 失败可能产生未转换 reservation。不得仅根据 timeout 释放额度。可以使用 DB transactional outbox（与 trade 原子写入）、可靠事件分发及 reconciliation 驱动 risk recovery；这属于建议，尚未确认现有实现。

### LP vs external execution

LP 自主成交时，内部 DB 可能是成交权威；DMA/agency execution 或外部 hedge 的事实可能首先在交易所或第三方产生，DB 只是记录。此时本地 not found 不代表外部没有成交，需要 intent journal、session recovery、drop copy、reconciliation 和幂等身份。

### Why Aeron Cluster may be unnecessary in the middle

如果 Trade Capture DB 已提供需要的 durability、transaction isolation、concurrency control 和 HA，Gateway 等中间环节不必重复建立独立 consensus boundary。可以用轻量 Active-Passive、低延迟 messaging、status query 和幂等恢复。中间环节仍需保证风险、身份、权限、审计、FIX session 等各自的不变量。

应用层不一定需要 event sourcing；持久化最终权威业务结果可能足以恢复 client outcome。但合规审计可能要求额外保存原始订单、价格依据、决策及时间戳。

## 21. Extended design review and interview answer

- [ ] Follower/replay 是否禁止真实外部副作用，且恢复 pending work？
- [ ] Timer scheduling、cancellation、expiry 是否具有确定性和恢复语义？
- [ ] 第三方 RPC 结果是否通过权威日志/事务成为共同输入？
- [ ] RPO 是否按已确认业务事实定义，RTO 是否包含完整 failover？
- [ ] DB commit 和 execution report 的先后关系是否明确？
- [ ] 35=H Not Found 是否会被误解为最终未成交？如何处理 late commit？
- [ ] 订单身份唯一性、重复请求、未知事务结果是否被正确处理？
- [ ] Risk reservation、hedging、审计记录的独立恢复是否覆盖？

> In an LP trading flow, we can deliberately minimize the consistency boundary to a single authoritative Trade Capture database transaction. A lost response does not invalidate a committed trade. The client treats a timeout as an unknown outcome and queries the authoritative order status using FIX OrderStatusRequest. With durable commit, idempotent order identity, and proper handling of late commits and risk reservations, lightweight active-passive middleware can be sufficient. Consensus is necessary only where the required agreement is not already provided by another trusted boundary.

## 22. Consolidated principles

- Role may affect output, but must not affect replicated state transitions.
- Time synchronization is not event ordering.
- Fast replay improves RTO; reliable committed history protects RPO.
- Replicate authoritative history reliably and reconstruct everything else cheaply.
- Timeout means unknown outcome, not rejection.
- Messages may be recoverable through business inquiry; authoritative facts must not disappear.
- Minimize the atomic business boundary rather than making every distributed processing hop transactional.

以上新增部分是架构分析和设计建议；未确认实际 DB HA/同步持久化配置、FIX 双边协议、去重键、订单有效期约束、risk reservation recovery、Slave 日志来源和跨机器 fencing，不能据此宣称实际生产系统已经实现 RPO=0 或 exactly-once。代码与图均为概念示例，未进行性能或编译验证。

## References

- Aeron Cluster Timers: https://aeron.io/docs/aeron-cluster/cluster-timers/
- FIX Trading Community standards: https://www.fixtrading.org/standards/
- Aeron Cluster documentation: https://aeron.io/docs/aeron-cluster/
- Aeron source and documentation: https://github.com/aeron-io/aeron
- Raft paper: https://raft.github.io/raft.pdf
- Linux bind(2): https://man7.org/linux/man-pages/man2/bind.2.html
- Linux socket(7): https://man7.org/linux/man-pages/man7/socket.7.html

本文为架构讨论总结，并非对实际生产系统的审计或性能验证。
