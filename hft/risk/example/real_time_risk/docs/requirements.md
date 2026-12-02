# 第一版实现需求

## 目标

使用 C++20 实现单进程、多个有界异步 pipeline 的实时 FX Spot 风险计算实例。逻辑维度、状态分区与物理 executor 分别配置。代码应能独立编译运行，并以明确预期值验证核心业务与失败语义。

## 功能需求

| ID | 需求 | 实现入口 |
|---|---|---|
| R1 | 多来源，有独立序列空间 | Sources、Feeder、Input |
| R2 | 新增、full replacement 修订、撤销 | Input::accept_trade、PositionActivity |
| R3 | transport/business 两层去重 | Input::receive / accept_trade |
| R4 | 乱序、连续前缀、缺口状态 | Input::Stream / publish_cut |
| R5 | 多维度、依赖 DAG | PositionActivity、ExposureValuation、AccountAggregate、GroupAggregate |
| R6 | D1/D3 独立 partitioner，共享不可变 payload | normalize_and_route |
| R7 | state ownership 唯一 | 各维度 owner 检查、Graph placement |
| R8 | 有预算、非阻塞 async_run | Node、BarrierNode、execute |
| R9 | 多输入一致 cut、静默分区完成标记 | BarrierNode、Cut |
| R10 | 不重复发送部分成功 fan-out | Node::flush_one |
| R11 | 风险值带业务版本、来源进度 | AccountRisk、JSON |
| R12 | 缺失/过期不输出伪造可用数值 | ValuationSnapshot、AccountRisk |
| R13 | 同一 journal 跨部署与 partition 数结果一致 | run_replay、测试 |
| R14 | 可重放日志及严格解析 | journal.cpp |
| R15 | 队列拥塞和依赖变慢仍可结束 | capacity=1/budget=1/slow B 测试 |

## 固定业务约束

1. 仅两个 USD quote FX pairs，三个币种。
2. 默认四个账户；accounts 集合可启动时配置。两相邻账户组成一个固定 group。
3. 每个成交有稳定 canonical ID 和 authority；修订为完整状态。
4. 修订可以改变数量、价格、cancelled，但不改变 routing identity。
5. Limit、Quote、Rate 的 version 在各自 entity 内递增，与 source session sequence 独立。
6. 限额只在 calc cut 检查；不保证捕获两个 cut 之间曾出现又消失的中间 breach。
7. cut 是本实例接纳顺序的一致前缀，不是外部源同步的物理时刻。
8. replay 使用相同业务参数，特别是 accounts 集合和 max_age_ms；修改这些参数相当于重新计算另一种风险策略。

## 正确性不变量

- 来源 expectedSeq 不跨 gap 前进。
- 同一业务修订不会重复改变状态。
- 每份可变状态只有一个 Logical Processor owner。
- 一个 SPSC 只有一个 producer、一个 consumer。
- 同一个 Node 不被两个 executor 并发执行。
- 每条边先交付当前 cut 的所有业务输出，再交付其完成标记。
- 收到某条边的 cut 后，不消费该边下一 cut 的消息。
- 结果的 position dependency 精确匹配，不能只比较较大的 scalar version。
- 缺失、冲突或过期状态不能输出 OK。
- 输出满时不能在当前线程等待 consumer 必须取得的执行权。

## 验收

测试必须包括预设业务数值、修订撤销、双层重复、乱序补齐、未补齐缺口、内容冲突、缺失行情、过期数据、空分区、capacity=1、budget=1、慢 B、多个线程部署、不同 partition 数、journal codec 与损坏日志拒绝。

运行统计只报告实际测量的整体执行耗时、消息数和队列指标，不将小样本结果解释为生产 latency SLA。
