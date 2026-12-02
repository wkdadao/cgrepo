# 验证结果

验证日期：2026-12-02。环境：Linux x86-64，GCC 14.2.0，C++20，pthread。

| 检查 | 结果 | 范围 |
|---|---|---|
| Release，`-O2 -Wall -Wextra -Werror` | 24/24 通过 | 全部业务、顺序、并发、部署及异常测试 |
| AddressSanitizer + UndefinedBehaviorSanitizer | 24/24 通过 | `ASAN_OPTIONS=detect_leaks=0`，未报告地址或 UB 错误 |
| ThreadSanitizer | 24/24 通过 | 包含并发 SPSC 与多线程 pipeline，未报告 data race |
| CLI：capacity=1、budget=1 | 通过 | 同一日志在 single/dual/split 的全部切点结果与版本一致 |
| 自定义 executor placement | 通过 | Node 前缀、单 Node 覆盖、多阶段共享线程 |
| CLI：record→replay→JSON | 通过 | 业务 JSON 精确相等，运行耗时与队列统计独立 |
| 1,000 笔成交场景 | 通过 | 修订、撤销、双层重复、乱序；独立最终数值 oracle |
| CMake 构建 | 未执行 | 此环境没有 CMake；实际使用提供的 `build.sh` 编译与验证 |

运行环境的 tracing 导致 LeakSanitizer 无法启动，因此只关闭 leak detection，再完整执行 ASan+UBSan 测试。**没有将泄漏检查记为通过。** 可在支持的本机环境去掉 `detect_leaks=0` 重跑。

完整输出在 `validation/release-tests.txt`、`validation/asan-ubsan-tests.txt`、`validation/tsan-tests.txt`。CLI 示例输出位于同目录；可重放输入和 JSON 位于 `examples/`。

## 验证命令

```bash
./build.sh
./build-release/risk_tests

./build.sh asan
ASAN_OPTIONS=detect_leaks=0 ./build-asan/risk_tests

./build.sh tsan
./build-tsan/risk_tests

./build-release/risk_demo --capacity 1 --budget 1 --verify-layouts \
  --record run.journal --json run.json
./build-release/risk_demo --replay run.journal --layout single --json replay.json
```

## 判断边界

这些检查为明确测试场景提供了较高信心，不构成全部输入和调度方式的形式化证明。没有验证真实交易所连接、生产级恢复、durability、HA、pre-trade 事务或性能 SLA。

`elapsed_us` 是完整图执行的墙钟耗时，包含线程启动等开销；队列满次数受到 OS 调度影响，不应作为不同版本的可靠性能排名。
