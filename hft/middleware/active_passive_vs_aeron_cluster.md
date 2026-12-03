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

## References

- Aeron Cluster documentation: https://aeron.io/docs/aeron-cluster/
- Aeron source and documentation: https://github.com/aeron-io/aeron
- Raft paper: https://raft.github.io/raft.pdf
- Linux bind(2): https://man7.org/linux/man-pages/man2/bind.2.html
- Linux socket(7): https://man7.org/linux/man-pages/man7/socket.7.html

本文为架构讨论总结，并非对实际生产系统的审计或性能验证。
