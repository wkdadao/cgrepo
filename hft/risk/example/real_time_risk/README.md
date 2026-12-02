# Real-time risk：C++20 多 Pipeline 示例

本项目把多 source 的成交、行情、汇率和限额事件，转换为可追溯版本的持仓、币种敞口、MTM、账户风险和账户组风险。重点是异步执行、状态 ownership、版本作用域、一致切点和 backpressure。

这是可运行的教学实例。实际使用 `std::map`、`shared_ptr`、动态分配及内存 journal；没有实现生产级网络接入、落盘确认、HA 或 pre-trade reservation，也没有宣称微秒级性能。

## 运行

需要 Linux、GCC 11+ 或支持 C++20 的 Clang、pthread。金额运算使用 GCC/Clang 的 `__int128_t` 扩展；没有第三方 C++ 库依赖。

```bash
./build.sh
./build-release/risk_tests
./build-release/risk_demo --verify-layouts --record run.journal --json run.json
```

也可以使用 CMake 3.20+：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/risk_demo --capacity 1 --budget 1 --verify-layouts
```

演示异常与 replay：

```bash
./build-release/risk_demo --scenario gap --verify-layouts
./build-release/risk_demo --scenario conflict --verify-layouts
./build-release/risk_demo --scenario stale
./build-release/risk_demo --scenario missing
./build-release/risk_demo --replay run.journal --layout single --json replay.json
```

正常场景最终值：

| Account | EUR/GBP 净数量 | USD 现金 | Gross USD | MTM USD | Decision |
|---|---:|---:|---:|---:|---|
| 1 | EUR +900,000 | -970,200 | 1,944,900 | 4,500 | BREACH |
| 2 | 0 | 0 | 0 | 0 | OK |
| 3 | GBP +400,000 | -496,400 | 997,200 | 4,400 | OK |
| 4 | 0 | 0 | 0 | 0 | OK |

Account 1 的 gross limit 最终更新为 USD 1m，因此触发限额。初始净买入 EUR 1m 被修改为 EUR 1.2m，另一 source 卖出 EUR 0.3m。Account 2 的成交被撤销。

## 从哪里读代码

| 文件 | 内容 |
|---|---|
| `include/risk/types.hpp` | 事件、版本、切点、快照、风险输出、运行参数 |
| `include/risk/queue.hpp` | 有界 SPSC、acquire/release、不可变消息指针 |
| `include/risk/runtime.hpp` | Logical Processor、pending fan-out、barrier 对齐 |
| `src/runtime.cpp` | 有预算的 `async_run` 与可配置 executor placement |
| `src/engine.cpp` | Input、Pipeline A/B/C 的具体维度与图连接 |
| `src/types.cpp` | 定点计算、示例 sources、JSON 输出 |
| `src/journal.cpp` | 记录 admitted merge order 与显式 cut；严格解析 |
| `src/main.cpp` | CLI、场景运行、跨部署 replay 比较 |
| `tests/risk_tests.cpp` | 业务数值、并发、背压、版本、缺口和 replay 验证 |
| `docs/design.md` | 架构、状态归属、顺序与 failure semantics |
| `docs/requirements.md` | 第一版需求与明确边界 |

建议先读 types，再读 `Node` / `BarrierNode`，然后按 Input → PositionActivity → ExposureValuation → AccountAggregate → GroupAggregate 阅读。

## Pipeline 与分区

```mermaid
flowchart TD
    S["五个 Source feeder"] --> I["Input：合并、校验、记录"]
    I --> A["Pipeline A：D1 Position / D3 Activity"]
    I --> B["Pipeline B：D2 Exposure / D4 Valuation"]
    I --> C["Pipeline C：D5 Account Risk"]
    A --> B
    A --> C
    B --> C
    C --> G["Pipeline C：D6 Group Risk"]
```

Input→B 传行情；Input→C 传汇率、限额。每条边也传 cut。图中一个盒子通常包含多个 Logical Processor。

| 维度 | State key | 独立分区函数 |
|---|---|---|
| D1 Position | Account + Instrument | `position_partition` |
| D3 Activity | Account + Venue | `activity_partition` |
| D2 Exposure | Account | `account_partition` |
| D4 Valuation | Account + Instrument | `position_partition` |
| D5 Account Risk | Account | `account_partition` |
| D6 Group Risk | Group | `group % partitions` |

同一个不可变成交对象会由 D1、D3 两条路共享，并可发往不同的 A partition。D1 的不可变持仓快照也由 D2、D4 共享。队列 envelope 持有 `shared_ptr<const ...>`，避免消费者读到被生产者修改的数据。

`Node` 对应一个 Logical Processor。`async_run(budget)` 是已有线程执行的有限步操作，不负责启动线程。调度器按名称前缀决定 placement：

这里把 `parallelIndex` 固定在 Node 实例中：调度某个 Node 等价于调用对应 pipeline 的 `async_run(parallelIndex,budget)`。`push(parallelIndex,event)` 的路由语义由 Input 的 partitioner 和 Node 的 pending delivery 实现；生产者随后对自己的 SPSC 尝试提交，满时保留消息。

| Layout | Executor 0 | Executor 1 | Executor 2 | Executor 3 |
|---|---|---|---|---|
| single | 所有 Node | — | — | — |
| dual | Sources、Input、A | B、C | — | — |
| split | Sources、Input | A | B | C |

`Graph::run` 是修改物理部署策略的入口。partition 数、pipeline 数和 executor 数分别独立；第一版只支持启动时配置。每个 Node 始终只属于一个 executor。

也支持从命令行自由指定 Logical Processor 的 executor。完整名称优先于较短前缀；前缀必须以 `.` 结尾。所有匹配会采用最长名称，未匹配的 override 会报错：

```bash
./build-release/risk_demo --layout single --executors 3 \
  --place A.=1 --place A.0=2 --place B.=2 \
  --place C.account.=1 --place C.group.=0 \
  --capacity 1 --budget 1 --verify-layouts
```

这里 A.0 与 B 在 executor 2，其余 A 在 executor 1，group 聚合回到 executor 0。每个 Node 仍只有一个 owner；配置不会把一个 Node 同时放到多个线程。

## 为什么不会在同线程背压时死锁

每条 producer→consumer 边有自己的 SPSC，源和目标即使共用线程也遵守同一个协议。

- 满队列不会触发内部无限重试，`async_run` 立即返回。
- 待发送 fan-out 有 cursor，成功发送的目标不会在重试时重复发送。
- 接收到 cut 的输入暂时停止消费，其他输入继续消费到相同 cut。
- 每次消息操作、待发送操作或单 key 计算都消耗 budget。
- 调度器继续运行其他 Node，使共享 executor 的 consumer 有机会释放容量。

`budget` 是工作项上限，不是硬实时执行时间上限。一次 map 操作、分配、OS 调度仍有不确定耗时。

## 版本与一致性

Source sequence、trade revision、state version、ingress sequence 和 cut epoch 是不同的版本空间。JSON 会输出每个账户使用的 position、quote、rate、activity 和 limit 版本，以及 cut 对应的各 source 连续进度。

每个 source 的缺口只阻止该来源继续 admit；其他来源仍可推进。已知缺口使 cut 带 `SOURCE_INCOMPLETE`，所有账户在这份 cut 上保守输出 UNKNOWN。正常流中 seq=3 先于 seq=2 到达，补齐后最终 cut 恢复完整。

第一版采用一致 cut：各处理阶段完成同一 admitted 输入前缀后才发布结果。barrier 到达一个输入后，该输入的未来事件保留在队列中，避免污染当前 cut。无业务更新的分区仍转发 cut；下游不需要等它下一次产生业务快照。

**Live 的跨 source merge order 取决于实际可用输入。** 不同部署的 live 执行不保证相同中间 cut。`--verify-layouts` 比较的是同一份已记录的 merge order 和 cut，在 single/dual/split 部署下所有 epoch 的业务值与版本 provenance；不能把它解释为分布式全局顺序保证。

## 业务口径

- 仅 EURUSD、GBPUSD；报价和交易对的 quote currency 均为 USD。
- quantity 为整数 base units，price 为每 base unit 对应的 micro USD。
- 成交是 full replacement revision；修改前移除旧贡献，撤销后贡献为零。
- `Trade.id` 是跨来源 canonical ID，`authority` 是固定修订权威。其他通道可转发同一事件；这里假设输入可信，不做身份认证。
- 成交修订不能变更 account/instrument/venue/authority。涉及这种修订需要显式撤销旧 route 并创建新 route，第一版检测后标记冲突。
- MTM = 净 base quantity × 估值价格 + USD 交易现金流。它是交易组合的简化经济价值，不拆分 realized/unrealized accounting PnL。
- account gross = 各币种净余额的绝对 USD 价值之和；会同时计入交易双币腿。它是本例定义的限额指标，不等同于通用 FX delta 或监管敞口。
- group gross = 各账户 gross 相加；不进行账户之间的风险抵消。group exposures 单独汇总净币种余额。
- Activity 是“当前有效成交”的笔数及 quote turnover，修订替换、撤销移除；不是永不减少的历史累计成交量。
- freshness 以 cut 的最大已接纳事件时间计算。ConfigSource 的有序 Tick 可以推进逻辑时间；没有额外真实时间 timer。
- 缺失或过期行情/汇率时，相关数值输出 `null`，不会用零伪装可用结果。
- quality flag 存在时 decision 为 UNKNOWN；数据齐备后才输出 OK/BREACH。group 继承成员账户状态，没有独立 group limit。

## Sanitizers

```bash
./build.sh asan
./build-asan/risk_tests
./build.sh tsan
./build-tsan/risk_tests
```

ASan+UBSan 检查内存和未定义行为；TSan 需要运行环境支持，容器的地址布局或权限可能阻止启动。实际验证结果见 `VALIDATION.md`。

## 后续可扩展点

实际接入可替换 feeder；large-scale 部署可考虑 dirty-key 发布、按 instrument 建立受影响持仓索引、对象池、紧凑 key、NUMA placement。生产恢复还需要一致 snapshot、可持久化 event log、确认语义、恢复会话协议和 fencing。这些均未在本例中伪实现。

当前 metrics 是整体耗时、消息数、队列满次数和高水位；没有端到端 p99/p99.9 延迟基准。教学 fixtures 的耗时不能作为性能承诺。
