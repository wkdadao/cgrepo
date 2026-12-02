# 设计与不变量

## 1. 先定义顺序的作用域

| 名称 | 作用域 | 能证明什么 | 不能证明什么 |
|---|---|---|---|
| source_epoch + source_seq | 一个 source session | 来源已连续接纳到哪个序号 | 跨来源全序 |
| Trade.revision | canonical trade ID | 该成交采用哪个修订 | 传输无缺口 |
| stateVersion | dimension + key | 该状态的更新版本 | 其他 key 同样新 |
| ingressSeq | 本实例的 admitted log | 实例选择的来源合并顺序 | 外部真实发生顺序、持久性 |
| Cut.epoch | 一次计算切点 | 哪些输出属于同一输入前缀 | 不同消息实体具有相同业务版本 |
| Cut.through | ingressSeq 前缀 | 各阶段必须完成的共同边界 | 只凭一个最大已见序号就能完成 |
| Cut.sources | 每个 source 的连续前缀 | 当前 cut 各来源版本向量 | 各市场在同一物理时刻发生 |

第一版 source epoch 固定为 1。其他 generation 会导致 INPUT_CONFLICT；不通过清零 expectedSeq 假装恢复。真正 reconnect 应先确定 replay/snapshot 边界，再显式切换会话。

source ingress 检查连续序号。经过 key 路由后，某个下游合法地只见到 ingressSeq 1、9、20；它不能把中间缺号解释成丢包。它使用上游沿同一 FIFO 边传播的 cut 来确认完成边界。

## 2. 具体计算路径

1. Feeder 为每个 source 提供独立有界 SPSC。多个 feeder 不能共同写同一 SPSC。
2. Input 收到乱序消息先放入该 source 的 reorder buffer。只 admit expectedSeq，补齐后逐条释放连续前缀。
3. admit 时分配 ingressSeq，写入内存 journal，再做业务修订校验和去重。业务 no-op 也占 ingressSeq。
4. 成交被共享给 D1、D3 各自的 owner；行情发往全部 B 分区；汇率发往全部 account 分区；限额发往其 account owner。
5. 每 N 条 admitted 事件产生一个 Cut，广播到 A/B/account 所有直接输入边。
6. A 完成当前 cut 的所有输入，按 key 发布 Position / Activity 快照，然后向所有 B/account 分区转发 Cut。
7. B 等待 Input + 全部 A 输入的同一 Cut，发布 Exposure / Valuation，然后向全部 account 分区转发 Cut。
8. account 聚合等待 Input + 全部 A + 全部 B 的 Cut，检查 Exposure 与 Valuation 的 position version 精确匹配，输出 AccountRisk。
9. group 聚合等待全部 account 分区的 Cut，输出 GroupRisk。
10. 所有 source 结束后仍产生 final Cut；即使 through 没变化，也保证最终完整性状态被传播。

完成标记总在该 producer 本 cut 的业务输出之后进入对应 FIFO。发送当前 Cut 的全部目标之前，producer 不开始处理下一 Cut。

## 3. Barrier 状态机

```mermaid
stateDiagram-v2
    [*] --> Reading
    Reading --> Reading: 更新数据或阻塞已到达 Cut 的输入
    Reading --> Computing: 所有输入到达同一 Cut
    Computing --> Computing: 每次处理一个 key
    Computing --> Publishing: 当前 Cut 的业务输出完成
    Publishing --> Publishing: 分步发送 Cut 并保留 cursor
    Publishing --> Reading: 全部发送成功且不是 final
    Publishing --> Done: 全部发送成功且是 final
```

实际 pending 输出拥有优先权；队列满时不推进 cursor。`async_run` 返回后 scheduler 才能继续其他 Node，包括位于同一 executor 的下游。

这允许不同阶段处于不同 epoch，但同一 Node 只保存当前计算 epoch 的可变状态。比当前 epoch 更新的输入保存在有界队列中，利用 backpressure 保留所需旧状态；无需在本例实现完整 MVCC。

代价是严格 cut 会受最慢相关输入影响。跨所有 partition 广播的 barrier 还可能放大等待范围。生产系统可采用按 key 的 dependency references 或更细的 progress frontier，但需要额外证明完整性与历史版本保留。

## 4. 状态替换与增量维护

D1 对每个 canonical trade 保存最后有效修订，对每个 Account+Instrument 保存净 quantity 与 cash。每次修订移除旧贡献后加入新贡献。D3 独立保存 Account+Venue 的有效成交状态，因此 D3 不依赖 D1。

D2 保存每个 PositionKey 的最后贡献，更新时先减旧贡献再加新贡献。相同 stateVersion 的相同快照是 no-op；相同版本不同内容是内部一致性错误。

D4 持有本 owner 的 position 快照和各 instrument 最新 mark。到 cut 时对每个 position 计算一次，行情变动也能触发重新估值。position.quantity=0 时 MTM 仅为 cash，不要求 mark。

D5 替换单账户 Exposure，以及各 Instrument/ Venue 的 Valuation/Activity 贡献。D6 替换各成员 AccountRisk，不直接累计重复完整快照。

关键实现选择：输入状态增量维护，每个 cut 发布全部已知 key 的快照；这是为了让 barrier 与版本路径容易阅读。每个 key 分步执行，整个 cut 的总工作仍为 O(已知 key 数)。规模扩大后应测量并改成 dirty-key 发布与稀疏进度协议。

## 5. Failure semantics

| 失败 | 行为 |
|---|---|
| 同一 transport ID 重复且内容相同 | 忽略，不新增 ingressSeq |
| 同一 transport ID 内容不同 | sticky INPUT_CONFLICT，之后 cut 不报告健康 |
| 同一 business revision 重复 | journal 记录 admitted event，但不重复路由业务变化 |
| 旧 business revision | 忽略业务状态更新，保留审计事件 |
| 相同 revision 不同内容 | INPUT_CONFLICT，不采用最后到达覆盖 |
| 来源缺口 | 保留该来源后续事件；其他来源继续；cut 标记 SOURCE_INCOMPLETE |
| 缺口补齐 | 连续释放；后续 cut 可以恢复完整 |
| reorder buffer 用尽 | 明确失败，要求恢复，不静默丢掉成交 |
| 队列满 | 保存 pending，返回 executor |
| 行情/汇率缺失或过期 | null + 具体质量 flag |
| 内部版本或 cut 不一致 | 抛异常；取消所有 executor，join 后向调用者报告失败 |
| 运行超过 timeout | 明确失败，避免教学程序无限等待 |

业务冲突是 sticky 的，因为没有实现人工裁决或权威 snapshot reset。来源缺口状态可以在真正补齐后清除。所有 cut 的质量状态都会进入 journal，replay 保留这一状态。

## 6. Replay 与恢复边界

Journal v1 记录所有 admitted Event 及 Cut，包括业务重复和旧修订；transport duplicate 与仍在 gap 后的消息不属于 admitted prefix。cut 的 source vector、time、flags 和 final 标记全部记录。

Replay 按记录的 ingress 顺序处理，并验证连续 ingressSeq、各来源连续 seq、cut 边界、source vector、logical time 和 final。业务校验重新执行，重新生成派生状态。

该文件是完整重放输入，不是 snapshot。写文件只调用 C++ stream，没有 fsync、复制或 durability ACK；进程崩溃后的可用前缀保证没有实现。截断文件因缺少 final cut 而拒绝加载。也没有实现外部副作用，因而不声称跨系统 exactly-once。

## 7. 定点金额

quantity 是整数 base units；价格与币种金额以 10^-6 为精度。中间乘法使用 128-bit，返回 int64 前检查溢出；币种转换明确采用 half-away-from-zero 舍入。

账户 gross 先按币种净额汇总，再转换每个币种的绝对值。不能将这个数与“每笔交易先算 gross 再求和”混为同一口径。Group gross 选择 sum(account gross)，而不是对 group net exposures 再计算 gross。

## 8. 尚未实现

- source 实际网络与异步 I/O adapter；gap 请求当前只暴露等待和不完整状态。
- 生产 snapshot/recovery、滚动会话切换、durability 和 HA。
- pre-trade check/reserve/commit/rollback、额度分配、原子风险预留。
- 运行时 rebalancing、partition migration、fencing。
- instrument、currency、group membership 的动态变更。
- 同线程 local handoff 优化、对象池、无分配热路径、CPU affinity / NUMA。
- 真实时间 freshness timer 与具有统计意义的 latency benchmark。
