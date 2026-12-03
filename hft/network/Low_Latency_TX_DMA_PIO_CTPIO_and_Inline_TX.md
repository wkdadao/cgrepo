# HFT Network — DMA, PIO, CTPIO and Inline TX

> 从 PCIe transaction、NIC datapath 和 CPU cost 理解小包低延迟发送；区分 Kernel Bypass、CPU Push、Cut-through、Inline 和 Batching。本文以 Linux/x86-64、Solarflare/AMD X2 及 NVIDIA mlx5 为主要讨论对象，并说明新一代网卡的差异。

## 1. 核心结论

- Kernel Bypass 不等于 DMA Bypass。Onload、ef_vi、DPDK 都可以绕过常规内核网络路径，但不一定绕过 TX DMA。
- 传统 DMA TX 是 NIC Pull；PIO/CTPIO 是 CPU Push。CPU 主动通过 MMIO 写入 NIC，可以省去 NIC 为读取 payload 发起的 PCIe read transaction。
- CTPIO 在真正的 cut-through 模式下，还可以在完整帧到达 NIC 前开始上线路发送。
- CTPIO 是小包、低排队、延迟敏感的理想选择；不是只适合低 PPS。平均频率、瞬时 burst、物理端口竞争、TX completion 等都影响实际效果。
- Onload/TCPDirect 可以自动使用 CTPIO；ef_vi 提供更底层的控制。DPDK 无跨厂商通用 CTPIO API，mlx5 的 Inline TX 和 BlueFlame 有相近思想，但并不等价。
- X2 的空 TX queue 和 DMA fallback 限制不能直接套到 X3/X4 Express。

## 2. PCIe、MMIO 与 DMA

### 2.1 两种数据搬运模型

| 概念 | 发起者 | 典型用途 |
| --- | --- | --- |
| MMIO Write | CPU | Doorbell、NIC PIO aperture、WQE push |
| DMA Read | NIC | 读取 Host Memory 中的 descriptor 或 payload |
| DMA Write | NIC | RX packet、TX completion 写入 Host Memory |
| PCIe Posted Write | Transaction requester | 写入数据，不需要对应的 PCIe completion TLP |
| PCIe Non-posted Read | Transaction requester | 发起读请求，等待携带数据的 completion |

MMIO 是 CPU 对映射设备地址的访问方式，不是 DMA。PCIe posted write 不等待对应的 read completion，但仍有 PCIe flow control、ordering、设备缓冲和链路传输时间；不能把 CPU store 返回理解为数据已上线路。

Write-combining (WC) 可以聚合 CPU 对设备 aperture 的写入。具体 MMIO ordering、barrier 和 flush 必须遵循 driver/hardware API；C++ release/acquire 本身不是通用的设备 I/O ordering 协议。

### 2.2 Conventional DMA TX: NIC Pull

~~~text
CPU:
  Prepare Ethernet frame in Host Memory
  Prepare TX Descriptor / WQE (address, length, flags)
  Publish descriptor, ring MMIO doorbell

NIC:
  Fetch descriptor if needed
  DMA Read packet payload from Host Memory
  Process TX pipeline (offloads, queue, arbitration)
  Transmit frame
  Generate completion according to API
~~~

典型 DMA Read 包含 NIC -> Host read request 和 Host -> NIC completion with data。Descriptor fetch 可能被 prefetch、cache、doorbell inline 等机制隐藏或省略，所以不能把所有网卡都建模为固定次数的串行 PCIe round trips。

DMA 的价值是 CPU 不需要逐字节把整个 payload 写入设备；NIC 可以异步读取多个 packet，并通过 queue、batch 和 offload 摊薄开销。

### 2.3 Traditional PIO: CPU Push

~~~text
CPU reads/builds packet
  -> MMIO writes to NIC PIO buffer
  -> Trigger transmission
  -> NIC sends buffered frame
~~~

PIO 在正常路径避免单独的 payload DMA Read，但 CPU 需要搬运数据。传统 Solarflare PIO 使用 adapter buffer；具体提交方式依硬件而定。PIO 本身不保证 cut-through。

### 2.4 CTPIO: CPU Push + optimized NIC TX path

~~~text
CPU / cache
  -> PCIe posted MMIO writes
  -> NIC CTPIO aperture / transmit engine
  -> network port
~~~

在经典 X2 CTPIO fast path，payload 不经常规 DMA fetch；在 ct 模式下，NIC 可以在完整 packet 经 PCIe 到达前开始发送。

CTPIO 不是消除 PCIe 传输，更不是禁止网卡所有 DMA。RX、completion、传统 fallback 等仍可能使用 DMA。

## 3. 为什么 CTPIO 可以更快？

小消息的发送开销通常由固定成本主导，而非内存带宽本身。CTPIO 的收益来自减少常规 descriptor / payload fetch、避免 payload DMA read round trip，以及缩短 NIC 内部 TX 路径。真正 cut-through 时还可以重叠 PCIe ingress 和 Ethernet egress。

可用以下概念模型分析（不代表实际硬件固定串行阶段）：

~~~text
T_dma  = host preparation + notification + fetch + NIC processing + wire wait
T_ctpio = host preparation + CPU MMIO push + CTPIO processing + wire wait
~~~

其中部分工作可以并行。应比较相同测量边界的实际关键路径，而不是简单相加所有阶段。

| 特征 | Conventional DMA | PIO | CTPIO (ct) |
| --- | --- | --- | --- |
| Payload transfer initiator | NIC | CPU | CPU |
| Separate payload DMA Read | 通常有 | 无 | 无（成功路径） |
| CPU copying cost | 低 | 较高 | 较高 |
| NIC buffering | 视硬件实现 | 通常先入缓冲 | 可边接收边发送 |
| Small packet send latency | 取决于实现 | 有低延迟优势 | 有很强的低延迟潜力 |
| Bulk / high PPS CPU efficiency | 通常有优势 | 需要实测 | 依硬件和负载 |
| Fallback | 不适用 | 依实现 | X2 有 DMA fallback |

DMA 并不是慢的技术，而是优化目标不同。DMA 强调异步搬运和 CPU efficiency，CTPIO 强调单包 TX latency。两者的吞吐量和 tail latency 没有跨所有硬件的固定排名。

## 4. CTPIO Modes：X2 的重要细节

AMD Onload 文档将经典 CTPIO 分为以下模式：

| Mode | Behavior |
| --- | --- |
| ct | PCIe ingress 与发送重叠；最低延迟潜力 |
| sf | 先接收完整 packet，再发送 |
| sf-np | store-and-forward，且避免发出 poisoned packet；X2 Onload 默认 |

因此 CTPIO 是一种 TX mechanism；真正的 cut-through 是其中一种模式。即使 sf/sf-np 不做 streaming transmission，仍然可以通过 CPU push 避免传统 payload DMA fetch。

X2 的 ct 模式适用于 10GbE，不适用于 25GbE；同一端口不同 VI 的模式可能相互约束（例如 sf-np 的端口级影响）。CPU 发送中断或推送不足时，ct 模式可能造成 underflow / poisoned frame。具体行为参考 [AMD CTPIO Modes](https://docs.amd.com/r/en-US/ug1586-onload-user/CTPIO-Modes)。

## 5. Onload、TCPDirect、ef_vi

三者属于不同的软件接口层，但都可使用支持的低延迟网卡 datapath：

~~~text
Onload:     socket API -> user-space TCP/UDP stack -> NIC TX
TCPDirect:  zf API     -> lightweight TCP/UDP stack -> NIC TX
ef_vi:      ef_vi API  -> raw frame / VI           -> NIC TX
~~~

| 特征 | Onload | TCPDirect | ef_vi |
| --- | --- | --- | --- |
| API | POSIX socket compatible | zf API | Low-level packet API |
| Protocol stack | 用户态 TCP/UDP | 用户态精简 stack | 应用负责需要的协议处理 |
| CTPIO | 自动选择 | 自动选择 | 显式 API / 代际相关 |
| 控制程度 | 中 | 高 | 很高 |
| 常见用途 | Existing TCP/FIX application | Low-latency TCP/UDP | Feed handler / custom transport |

### 5.1 Onload configuration (经典 X2)

~~~bash
EF_CTPIO=1 onload ./trading_app

# 仅在支持的网卡、端口速率及配置上测试：
EF_CTPIO=1 EF_CTPIO_MODE=ct onload ./trading_app
~~~

- EF_CTPIO=0：不使用该可选路径。
- EF_CTPIO=1：资源可用时启用（默认）。
- EF_CTPIO=2：在硬件支持但无法分配资源时，stack creation 失败；不是强制每个 packet 都命中 CTPIO。
- EF_CTPIO_MAX_FRAME_LEN：经典 Onload 可选 CTPIO 路径的 frame size 限制。
- EF_CTPIO_MODE：选择 ct / sf / sf-np。

X2 Onload 默认 sf-np。满足 frame length 及 VI TX queue 等条件才选择 CTPIO，否则可能使用 PIO/DMA。应检查应用 socket 是否实际 accelerated，而不仅仅检查环境变量。

### 5.2 ef_vi X2 fallback

~~~cpp
// Conceptual X2 example; VI configured with EF_VI_TX_CTPIO.
// dma_addr points at a registered buffer containing the same frame.
ef_vi_transmit_ctpio(&vi, frame, len, ct_threshold);

int rc = ef_vi_transmit_ctpio_fallback(
    &vi, dma_addr, len, request_id
);
// Handle rc according to the API contract.
// Keep the fallback buffer valid until the corresponding TX completion.
~~~

X2 需要按 API 规则提交 fallback descriptor，且应在同一 VI 提交后续发送前完成该步骤。成功 CTPIO 不需要再走一次正常 payload DMA transmit；fallback 不是主动重复发送。无论成功路径还是 fallback，都要处理 TX completion 和 buffer ownership。

代码仅示意接口，不是可直接运行的程序；省略 PD、VI、MR、packet construction、checksum 和错误处理。X2 架构的具体流程见 [Using CTPIO with ef_vi](https://docs.amd.com/r/en-US/ug1586-onload-user/Using-CTPIO-with-ef_vi)。

## 6. DPDK：Inline TX 与 BlueFlame

DPDK 是跨厂商的 userspace packet processing framework，不是某个固定的 NIC TX datapath。rte_eth_tx_burst() 最终由 PMD 和硬件执行。DPDK 支持 kernel bypass 和 polling，但通常仍有 DMA。

### 6.1 NVIDIA mlx5 Inline TX

~~~text
Normal WQE:
  [Control | Address + Length] ---> external payload buffer

Full Inline WQE:
  [Control | Packet bytes]
~~~

完整 inline 将 packet bytes 放进 WQE，消除额外读取 payload buffer 的 DMA transaction。NIC 仍可能需要读取 WQE 本身；partial inline 只消除对应部分的独立 payload fetch，不能称为完全免 DMA。

### 6.2 BlueFlame

BlueFlame 将 latency-critical WQE 通过 MMIO 推向设备，而不是仅通知 NIC 去 fetch WQE。若完整 inline WQE 可通过该路径推送，就有机会同时省去独立 WQE fetch 与 payload fetch。

但要区分以下概念：

- Inline data：WQE 中包含 payload。
- MMIO doorbell：通知设备有新 WQE，可能只包含部分控制信息。
- BlueFlame WQE push：通过设备 aperture 提交 WQE 内容。
- Cut-through：NIC 在完整 frame 到达前开始发送；不能仅凭 Inline 或 BlueFlame 推断支持。

DPDK mlx5 PMD 不保证每次发送都采用完整 BlueFlame push。实际路径与 PMD 版本、WQE 大小、硬件和配置相关。Inline + BlueFlame 的组合思想更接近 CPU Push / PIO；不应直接称作 Solarflare CTPIO 的等价实现。

### 6.3 mlx5 PMD 参数示例（DPDK 25.07 文档）

| Parameter | Meaning |
| --- | --- |
| txq_inline_min | 最小 inline 长度，可能受硬件要求约束 |
| txqs_min_inline | 启用可选 inline 的 TX queue 数量门槛；0 取消该门槛 |
| txq_inline_max | 普通 SEND 的完整 packet inline 长度上限 |
| txq_inline_mpw | Enhanced MPW 路径的完整 inline 长度上限 |
| txq_mpw_en | Enhanced Multi-Packet Write 控制（需检查版本及硬件支持） |

~~~bash
./dpdk-app -l 2-3 \
  -a 0000:03:00.0,txqs_min_inline=0,txq_inline_max=256
~~~

~~~cpp
// Single packet submission is valid: batching is not mandatory.
uint16_t sent = rte_eth_tx_burst(port_id, queue_id, pkts, 1);
// If sent == 0, caller still owns the unsent mbuf.
~~~

示例用于 ordinary SEND 路径的 inline 实验。eMPW 有独立的 inline 参数，driver 也可能调整长度和 descriptor 资源。不能把设置 txq_inline_max 理解为强制使用 BlueFlame 或 cut-through。

Solarflare sfc_efx PMD 与 ef_vi 并非同一个 TX 软件实现；即使硬件具备 CTPIO，也需要确认当前 PMD 的实际支持，不能从设备型号自动推导出 CTPIO 可用。未在本文验证具体 sfc PMD 版本的实现。

## 7. CTPIO 是否只适合低频、小包？

**小包 + low TX backlog + latency sensitivity 是理想组合；低频不是必要条件。**

经典 X2 的 Onload fast path 要求对应 VI TX queue 为空且 packet 长度合格，同时一个物理端口的 CTPIO push 存在共享资源限制。所以平均 PPS 只是间接指标。

| Workload | X2 CTPIO suitability | Reason |
| --- | --- | --- |
| Small, intermittent orders | 很高 | Queue 常为空，延迟收益重要 |
| Small, evenly spaced high PPS | 可能很高 | 取决于 TX service / completion 和实际竞争 |
| Small burst | 需测试 | 瞬时 backlog 和竞争增加 fallback |
| Large frames | 受限制 | CPU copy、frame-size threshold |
| Sustained near line rate | 需测试 | Port / PCIe / CPU / queue pressure |
| Bulk replay/snapshot | 通常优先 DMA / RDMA | CPU efficiency 与吞吐更重要 |

### 7.1 Wire serialization model

假设 Ethernet frame size L 已包含 FCS，Preamble/SFD 8 bytes，IFG 12 bytes。对于 R Gbps 链路：

~~~text
T_wire(ns) = (L + 20) * 8 / R
Line-rate PPS = 1e9 / T_wire(ns)
Utilization = PPS * T_wire(ns) / 1e9
~~~

10GbE 示例：

| Frame bytes (including FCS) | Wire occupancy | Theoretical max PPS | Utilization at 1M PPS |
| ---: | ---: | ---: | ---: |
| 64 | 67.2 ns | 14.88 M | 6.72% |
| 128 | 118.4 ns | 8.45 M | 11.84% |
| 256 | 220.8 ns | 4.53 M | 22.08% |
| 1518 | 1230.4 ns | 0.81 M | 123.04% (not sustainable) |

例如 1M PPS、128 B 的平均间隔为 1 us，理论链路利用率仅 11.84%。这说明高 PPS 不自动意味着 link saturated。

但链路低利用率不是 CTPIO 高命中率的充分条件：TX completion reclamation、CPU scheduling、VI arbitration、多个 TX producer、PCIe service time、switch queue 等都会影响排队。相同平均 PPS 下，均匀流量和 burst 流量可能有完全不同的 p99.9。

## 8. Hardware Generation：不要将 X2 限制泛化

| Adapter / Datapath | TX model |
| --- | --- |
| Solarflare X2 | 可选 CTPIO，与 PIO / DMA 共存；经典 fallback |
| AMD X3 (e.g. X3522) | CTPIO 是唯一硬件发送方式；不同资源模型 |
| AMD X4 Express datapath | 使用新 CTPIO 实现 |
| AMD X4 other datapath | 不在本文假定与 Express 相同 |

X3/X4 Express 的软件兼容 API 名称可能保留传统 DMA send 形式，但不代表底层实际使用与 X2 相同的 DMA 发送路径。新代际仍然有有限 TX aperture / buffer 和 backpressure，不能假定永远无排队。

必须依据 NIC 型号、固件、所选 datapath、driver/Onload 版本和官方 guide 验证，而不是单纯设置 X2 的环境变量。

## 9. 与其他网络优化的关系

| Technique | Optimizes |
| --- | --- |
| Onload / DPDK / ef_vi | Kernel network path |
| Busy polling | Interrupt / wakeup / scheduling latency |
| CPU affinity / NUMA locality | Migration / remote memory access |
| Zero copy | Unnecessary software copies |
| Inline TX | Separate payload DMA fetch |
| BlueFlame | WQE fetch, where full push is used |
| CTPIO | Conventional TX fetch / datapath |
| Cut-through | Waiting for complete frame |
| Batching | Amortized per-packet fixed cost |
| RDMA | Remote memory access and protocol offload |

Aeron UDP、TCP、RDMA 属于不同传输/编程模型，而 DMA/PIO/CTPIO 是 NIC 发送路径优化。它们不是互斥选择。比如 Onload TCP 可以使用 CTPIO，Aeron UDP 可在适用部署中使用 Onload；不能因为底层优化就省去 ordering、retransmission、application ACK、replay、recovery、fencing 等可靠性协议。

Aeron 的 Media Driver 与 log buffer 解耦、reliable multicast 可优化 fan-out；Onload TCP 可优化一对一 socket path。选择应依据 end-to-end semantics 和实测，而不是仅凭协议名称。

## 10. HFT 场景与 Benchmark Plan

### 10.1 应用选择

| Scenario | Consideration |
| --- | --- |
| Order Entry / Cancel / Amend | 小包、相对低积压；优先测试 CTPIO |
| RFQ response | 单次响应延迟敏感 |
| FX quote streaming | 测试实际 burst 与 shared port 竞争 |
| Market Data RX | CTPIO 不直接优化 RX；另测 RX DMA / polling |
| Market Data fan-out | 同时考虑 multicast、PPS 和批处理 |
| Archive replay / snapshot | 通常优先 throughput-oriented path |
| Multi-tenant NIC | 评估 VI/port arbitration 和 CPU isolation |

### 10.2 Measurements

~~~bash
ethtool -i eth0
ethtool -S eth0 | grep -i ctpio
onload_stackdump lots
~~~

Counter 名称和可用性依 driver/firmware 而定。经典 X2 文档包含 ctpio_success、ctpio_vi_busy_fallback 等计数；应结合对应版本的 [CTPIO Statistics](https://docs.amd.com/r/en-US/ug1586-onload-user/CTPIO-Statistics) 解读。若同时运行多个应用，port-level counter 不一定代表单个 flow。

对比 CTPIO enabled / disabled，X2 的 sf-np / ct（支持时），DMA baseline，mlx5 inline enabled / disabled。固定 frame size、network topology、CPU/NUMA、频率、PCIe configuration、socket protocol 及消息语义。不同 NIC 对比需单独说明硬件差异。

| Test dimension | Metrics |
| --- | --- |
| Idle single packet | Host submission-to-wire latency |
| Uniform PPS sweep | p50/p99/p99.9/p99.99, PPS, CPU cycles |
| Bursts at fixed mean PPS | Queue depth, oldest age, fallback ratio |
| Multi-VI / multi-core | Port contention, fairness, fallback |
| Frame size sweep | Threshold behavior, CPU copy cost |
| Interrupt / scheduler interference | Tail, poison/error counters, recovery |
| Sustained high load | Throughput, drops, retry, CPU/PCIe pressure |

区分以下测量边界：application send() duration、NIC hardware TX timestamp、wire first/last bit、peer receive timestamp、end-to-end application latency。send() 返回或 TX completion 不一定代表 remote application 已收到，更不等于业务 commit。使用 open-loop 或等价方法避免 coordinated omission，并验证无静默丢包。对于不同传输模式，确保可靠性语义和 offered load 可比。

## 11. Interview Summary

**Q: Why can CTPIO be faster than DMA for small packets?**

DMA is optimized for asynchronous data movement and CPU efficiency. Conventional NIC transmit fetches descriptors and payload from host memory. CTPIO instead pushes packet bytes over PCIe MMIO writes directly into an optimized transmit datapath. It avoids the conventional payload DMA read on the fast path, and in cut-through mode can overlap PCIe ingress with wire transmission. It trades CPU work for lower latency.

**Q: Does Onload support CTPIO?**

Yes, on supported hardware and configurations. The socket API can remain unchanged; Onload selects the available transmit mechanism. On classic X2, packet length, TX queue state and CTPIO resources affect whether a send uses CTPIO or another path.

**Q: Does DPDK have an equivalent?**

DPDK has no universal CTPIO interface. NVIDIA mlx5 supports packet inlining into WQEs, and BlueFlame can push WQEs via MMIO. A fully inlined pushed WQE can avoid separate fetches, but neither concept implies cut-through on the wire, and the exact PMD path must be verified.

**Q: Is CTPIO only suitable for low-frequency traffic?**

No. Small frames and low instantaneous backlog are more relevant than average PPS. Uniform high-PPS traffic may still have low link utilization. Bursts, competing VIs and completion handling can cause fallback on classic X2. Newer X3/X4 Express transmit architectures differ.

## 12. References and limitations

- AMD Onload User Guide: [CTPIO](https://docs.amd.com/r/en-US/ug1586-onload-user/CTPIO), [Capabilities](https://docs.amd.com/r/en-US/ug1586-onload-user/Capabilities), [CTPIO Modes](https://docs.amd.com/r/en-US/ug1586-onload-user/CTPIO-Modes).
- AMD: [Using CTPIO with Onload](https://docs.amd.com/r/en-US/ug1586-onload-user/Using-CTPIO-with-Onload), [EF_CTPIO](https://docs.amd.com/r/en-US/ug1586-onload-user/EF_CTPIO), [Using CTPIO with TCPDirect](https://docs.amd.com/r/en-US/ug1586-onload-user/Using-CTPIO-with-TCPDirect).
- AMD: [Using CTPIO with ef_vi](https://docs.amd.com/r/en-US/ug1586-onload-user/Using-CTPIO-with-ef_vi), [CTPIO Statistics](https://docs.amd.com/r/en-US/ug1586-onload-user/CTPIO-Statistics).
- AMD X3522: [Transmit](https://docs.amd.com/r/en-US/ug1523-x3522-user/Transmit); AMD X4: [X4 Series Overview](https://docs.amd.com/r/en-US/ug1739-x4-series-user/X4-Series-Overview), [Latency Tests](https://docs.amd.com/r/en-US/ug1586-onload-user/Latency-Tests).
- DPDK 25.07: [NVIDIA MLX5 Ethernet Driver](https://doc.dpdk.org/guides-25.07/nics/mlx5.html).
- NVIDIA: [Messaging Accelerator known issues (BlueFlame)](https://networking-docs.nvidia.com/vmaswum/9884/known-issues).

本文的 PCIe 模型为原理级简化；具体硬件支持以对应版本文档为准。Wire time 是理论计算，并非实测。配置与代码为实验示意，未在目标 NIC 上编译或验证。不存在本文所能证明的跨厂商绝对延迟排名。

**Optimize the critical path, not just the transport label.**
