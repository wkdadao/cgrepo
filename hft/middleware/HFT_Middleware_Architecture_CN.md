# HFT Middleware Architecture

高频交易中间件与可靠交易架构 · 第三版 · 整合扩充版

版本日期：2026-12-15。28 章 / 4 个附录。中文说明，保留 English technical terminology。

## 阅读指南

面向熟悉 C++、Linux 和交易系统的读者。每章沿着问题、机制、不变量、失败路径、算例和练习展开。建议先读 01/04/19/20/21/22/23，再按产品或业务场景查阅；RPC/订阅看25-26，LP Last Look 与权威成交边界看27，横向选型与排查看28。

本文区分四类内容：原理/协议事实、常见实现模式、工程设计选择、带假设的算例。原理性结论置信度高；平台选型和本系统性能推断置信度中，需结合实际版本、配置及测量。代码中的 transport、存储和外部执行语义不因使用同一整数类型或 API 名称就等价。

### 本版整理范围

保留原25个专题、面试/笔试/OA体系与六组C++参考实现；将原先附在117页主体后的补充讨论并入Kafka、Solace、Aeron、HA和RPC等对应主题。新增通信Framework/发现/订阅、LP Last Look/成交恢复、三种日志系统选型和运行排查三个章节。

重点补充状态所有权、进度坐标、背压、消息生命周期、snapshot/replay、Raft安全性、未知结果、fencing、RPC runtime和Last Look streaming的有效性条件。统一目录、书签、页码、表格和矢量示意图，修复旧补充页中的断行与部分字符问题。

### 如何使用

先明确ordering domain、业务身份、ACK/commit、允许故障和外部副作用，再讨论middleware。算例都需带单位与假设；面试回答按“目标-不变量-数据路径-代价-崩溃窗口-验证”组织。不要把吞吐均值当tail latency，也不要将产品的exactly-once扩展到未参与协议的外部系统。

正文中带编号的参考标记指向附录B列出的官方/原始资料。固定Kafka 4.0机制说明，不宣称它是最新版本；其他在线文档与master源码部署前应固定release。未进行真实生产平台的网络、持久化、failover或性能认证。

<!-- CONTENTS -->

## 01 | Queue / Log / Stream / Pub/Sub

设计问题：消息在被消费后是否仍然存在？谁拥有进度，谁承担慢消费者的成本？

### 1.1 四种抽象与生命周期

Queue 是待处理工作集合；竞争消费者通常分摊消息，而非每人得到一份。Log 是按顺序追加的历史，每个读取者维护独立 cursor；保留期而不是某个 consumer 的 ACK 决定何时删除。Stream 是有序数据流，可以是transient live stream，也可以由录制系统提供历史。Pub/Sub 表达生产者与订阅者的解耦，既可能是瞬时广播，也可能是持久订阅。

Broker 与 brokerless 是部署拓扑，与上述语义正交。

| 模型 | 消费进度 | 回放 | 背压来源 |
| --- | --- | --- | --- |
| SPSC work queue | 单 consumer | 默认无 | 容量耗尽 |
| Broadcast ring | 每个 consumer cursor | 有限内存窗口 | 最慢 gating reader |
| Kafka partition log | 每组/分区 offset | retention 内 | 磁盘、producer、lag |
| Aeron stream +Archive | position / recording | 录制范围内 | transport window、recorder |
| Topic Pub/Sub | 每个订阅语义不同 | 视产品 | broker 或接收端 |

### 1.2 从可见到可恢复的进度

消息可以经历 accepted、published、received、applied、recorded、durable、committed、checkpointed 等边界；这些边界不是所有系统都相同的线性链。Published 是本地发布，不是远端交付；recorded 不一定经过同步存储；replicated 不等于 consensus commit；applied 不一定已经 checkpoint。对每个 position标注 lineage、单位、inclusive/exclusive 语义。

业务 ACK 应声明承诺了哪一个边界。

### 1.3 Broadcast ring 与消费能力

设 P 是最后发布序号，C_i 是 consumer 已连续完成的最后序号。已占用容量近似 P - min(C_i)，前提是固定gating 集合且没有未发布 claim。慢 reader 会限制复用。非 gating reader 必须使用安全的数据复制或独立存储；直接读正在被覆盖的 C++ 对象会产生 data race。

容量 B 只能吸收有限积压，不能解决持续 λ > μ 的问题。

### 1.4 HFT 使用场景

完整报价（每 key 的最新有效状态）在明确版本和 freshness 条件下允许 conflation；增量 order book、fill、reservation 不能静默丢掉。对于多个风险维度，可通过权威输入 log 及独立 cursor隔离 analytics reader；真正依赖该状态的 admission 仍必须等业务 readiness。

恢复时 checkpoint 必须和 applied cursor 一致：先推进cursor 后持久化状态可能丢更新，反过来可能重复应用。

### 1.5 面试与验证

问：Publisher success 是否说明消息不会丢失？ 不。必须区分接受到本地队列、对端传输 ACK、业务提交及故障模型。 问：为什么 queue 不适合无限历史 replay？ 消费后通常释放空间；需要独立日志及保留策略。测试慢consumer、queue full、consumer crash、恢复重试和重复业务ID；记录 oldest-event age 而不只是 depth。


### 1.6 先写消息合约，再选通信产品

建立一条 stream 时，至少明确六件事：数据身份、排序域、投递保证、允许丢失的条件、恢复来源、最终 ACK。它们可以独立变化。例如同一个 Solace topic 可用于报价快照或成交事实；不能仅凭 topic 名推导可靠性。Queue 也可以是持久工作队列，Log 也可能仅在易失内存中保留。

| 合约项 | QuoteState 示例 | FillEvent 示例 |
| --- | --- | --- |
| Identity | sourceEpoch + instrument + version | venue + execution scope + ExecID |
| Ordering | 每 instrument 单调版本 | venue 规定的 session/trade 顺序 |
| 丢失规则 | 完整新状态可覆盖旧状态 | 不可静默省略 |
| Readiness | snapshot 完成且未过期 | 连续恢复到业务要求的位置 |
| Recovery | 新快照 + 后续增量 | 权威日志、venue replay、对账 |
| ACK | 可只表示缓存已更新 | 指定可恢复的业务应用边界 |

一个常见错误是把“所有订阅者都收到”写成没有期限的承诺：订阅者可能永久离线，存储容量却有限。因此合约必须包含最大离线时间、retention、重新初始化方式，以及历史已过期时的明确错误。

### 1.7 进度坐标需要类型，而非全部使用 uint64_t

`BusinessSeq(105)`、`KafkaNextOffset(105)`、`AeronEndPosition(105)` 数值相同也不可直接比较。完整坐标应包括 log/source identity、epoch、partition/session、单位和边界约定。业务序号 105 常表示“105 已完成”；Kafka committed offset 105 通常表示“下次从 105 开始”；Aeron position 是包含头、对齐和 padding 的字节位置。

工程选择：用不同的强类型封装这些坐标，并为跨域转换建立可恢复映射。例如只有知道业务事件 105 对应的 frame end position，才能用 Archive 进度判断它是否录制完成。多分区恢复通常需要 offset vector，压成一个最大值会丢失信息。

### 01 · 面试、笔试与 OA

消息生命周期与语义Queue 是交接机制，不是历史事实来源。先问一份数据是否会被多个消费者独立消费，再问是否需要重放。可靠性与排序的作用域必须写进接口 contract，而不是由 broker 或 socket名称推断。

#### Q1　为什么一个可靠 TCP connection 后面仍然需要 journal？

参考回答　TCP 保护活跃连接的字节流。进程在读取后、业务提交前崩溃时，TCP 不知道哪些业务事件已应用。Journal 负责跨连接、跨进程恢复；持久化消费位置必须与业务状态一致。

#### Q2　为什么一个慢 analytics reader 不应该卡住交易？

参考回答　将其从关键 gating 集合移出，使用持久日志和独立 cursor；不能仅关闭 gating 后直接读被覆盖的 ring。明确 retention、落后上限、重新初始化策略。

笔试 / Worked example

#### P=1200，两个 gating reader 的连续完成位置分别为 1100、1150。容量 128，无未发布 claim。还能接受多少条？

占用=1200-min(1100,1150)=100；可用=28。即使第二个 reader 已处理更多，第一个仍限制回收。移除第一个之前必须保证它不再访问旧 slot。

OA / Implementation exercise

#### 实现 bounded broadcast log：一个 writer、N 个独立 reader，支持 publish、poll、advance。

用绝对序号映射到 ring slot；只有所有必要 reader 完成后才能覆盖。区分读取与完成。测试环绕、慢 reader、空队列和 full；容量 O(C+N)，publish 最坏扫描 O(N)，缓存最小 cursor可降低常见路径成本。


## 02 | Ring Buffer / Disruptor / Broadcast Queue

设计问题：如何让多个 stage 共享事件而不用为每个 stage 复制，并保持安全的 publication与reclamation？

### 2.1 Ring 与内存序

N 为 2 的幂，slot = seq & (N-1)。完整 sequence/generation 用于区分复用后的 slot。Single producer 先构造payload，再 release-store 发布 cursor；consumer acquire-load cursor 后读payload；consumer 完成所有访问后 release-store 已完成 cursor，producer acquire 后才可覆盖。

两个 cursor 应避免 false sharing；缓存对方cursor 及 batch 更新可以减少 coherence traffic。C++ 中对象构造、析构及引用寿命也必须被保护。

```
// Conceptual SPSC: fixed slots, one writer and one reader.
if (write - cachedRead == N) {
    cachedRead = read.load(std::memory_order_acquire);
    if (write - cachedRead == N) return false;
}
slots[write & (N-1)] = value;
published.store(++write, std::memory_order_release);
```

消费端先 acquire published，再读取 slot，最后 release 更新 read。假设计数器无未处理溢出、对象已构造且assignment 不抛异常；真实代码需要完整初始化、边界测试及 cache-line 布局。

### 2.2 Disruptor：sequence-based dependency graph

Consumer 可以依赖 producer 和其他 consumer 的 sequence barrier。若同一域里风险计算至110、journal commit 至 107，执行前沿最多 107；实际还需 Risk Accepted 和执行权。Ring 只保护内存交付，不提供 durable journal、重放、HA。

多个 reader 读取共享 immutable event 安全，但多 stage 对同一 cache line 写不同字段也可能false sharing；用 per-stage sidecar/SoA 或独立 ownership。

### 2.3 Multi-producer claim gap

A claim 101 后暂停；B、C 已发布 102、103。最大 claimed 或最大 completed 都不能代替contiguous published。多 writer 需 per-slot availability/generation，consumer 只能处理连续前缀；超时不能直接覆盖可能恢复的 writer。

替代方案 N×SPSC + single writer multiplexer 可消除共享 RMW 热点，代价是轮询与routing。

| 实现 | 优势 | 代价 |
| --- | --- | --- |
| SPSC | 简单、低 coherence | 单 producer/consumer |
| MPSC / MPMC | 灵活 | CAS、重试、reclamation |
| Disruptor broadcast | 依赖图、共享 payload | gating 与 slot lifetime |
| N×SPSC | 隔离 producer | 内存、空队列轮询 |

### 2.4 调度与测试

Busy spin 降低唤醒延迟但占用 core；yield/park 节能但增加 tail。Opportunistic batch 处理现有消息，不等待填满；限定 work budget 防止饿死其他 agent。不要仅凭 lock-free atomic 宣称整个系统 wait-free：publication gap、backpressure 和业务依赖都可能阻止进展。

问：如何处理 stalled producer？ 必须用已验证的 abort/unblock 与 fencing；不能任意跳过业务事件。验证满/空边界、wrap、slow gating consumer、producer stall、不同 NUMA/SMT、p99.9 与公平性。


### 2.5 两条 happens-before 与异常安全

正向 publication 证明：写 payload 先于 release-store published；consumer acquire-load 观察该值后，才访问 payload。反向 reclamation 证明：consumer 最后一次访问先于 release-store consumed；producer acquire-load 观察完成后才复用 slot。第二条关系保护对象寿命，不能因“只有一个 writer”而省略。

若 `T` 的构造或移动会抛异常，应规定 claim 失败如何回滚，是否允许空洞，以及何时析构。返回 `T*` 的 peek API 还必须声明指针在 advance 之前有效。把该指针交给异步回调后立即 advance，会让 producer 合法覆盖仍被使用的数据。

### 2.6 Broadcast、工作分发和流水线依赖的差别

Broadcast 表示每个 reader 都观察事件；worker queue 表示一个任务由某个 worker 完成。Disruptor dependency barrier 可以表达“Execution 等 Journal 和 Risk”，但 readiness 不只是两个 cursor 的最小值，还包括 Risk 对该订单的接受结果、日志承诺的故障范围和有效执行权。

若 Risk 与 Journal 同时修改 event，不能默认“不同字段就安全”。必须证明字段无冲突访问、写完成的发布顺序，以及 consumer 读取的版本。常见实现选择是 immutable input + stage-owned result array，减少共享可变对象及 false sharing。

### 2.7 从 N×SPSC 推导容量与公平性

8 个 producer 对 4 个 owner 全连接需要 32 条 SPSC。每条 4096 个 128B slot，仅 payload 就是 16MiB；还需 cursor、padding 和对象开销。优势是没有共享 producer CAS 热点，代价是 owner 扫描空队列和冷缓存。

单轮每 source 限额 B，只能限制一次调度占用；在目标 owner 已满时还需保留 pending ownership。若一次 fan-out 有 3 个目标，前两个成功、第三个满，不能从头重发而让前两个重复产生副作用。可维护目标 bitmap 或独立 destination cursor。

### 02 · 面试、笔试与 OA

并发队列与 publication证明两条 happens-before：producer 写 slot 到 consumer 读 slot；consumer 结束访问到producer 重用 slot。只有第一条不足以保证对象复用安全。CAS claim 与 publication 是不同动作，连续可见前缀可能被暂停的 producer 阻塞。

#### Q1　SPSC 中为什么 producer 和 consumer 都需要 release/acquire？

参考回答　正向保证 payload 可见，反向保证 slot 在 consumer 完成访问后才重用。各自私有cursor 可以普通读写或 relaxed；跨线程交换的 cursor 需要正确同步。

#### Q2　MPMC 的 CAS 成功是否等于 wait-free？

参考回答　不是。CAS 重试次数可能无界，而且 claim 后暂停会造成 publication gap。还要区分局部 primitive 的 progress guarantee 与整个队列、消费和回收路径的保证。

笔试 / Worked example

#### 容量 1024，三个线程依次 claim 1001、1002、1003；1001 未发布，后两条已发布。consumer 可以前进到哪里？

若要求严格顺序，最多到 1000。1024 容量只决定物理 slot，不能消除 gap。不能因timeout 覆盖可能恢复的 writer。

OA / Implementation exercise

#### 实现 C++20 bounded SPSC，push/pop 不阻塞，支持 wrap-around。

参考附录 C 的完整实现。证明双向 release/acquire；容量满立即返回 false；单线程分别拥有本地 cursor。每次 O(1)，内存 O(C)。测试 N=1、空/满、跨 ring 边界、双线程顺序验证。


## 03 | Shared Memory IPC / Zero-copy

设计问题：跨进程通信怎样利用共享物理页，同时保证地址、同步、崩溃和生命周期安全？

### 3.1 地址空间与数据路径

Linux 可使用 shm_open + mmap、memfd_create（FD 传递）、file-backed mmap 或HugeTLB。相同物理页可能映射到不同 VA，不应在 wire/segment 中保存普通裸指针、STL container、vtable 等进程专有结构。使用offset、index、generation 及稳定 ABI。

Shared memory 不自动持久化；file-backed mapping 的 release/acquire 也不替代 msync/fsync。

```
struct Handle {
    uint32_t segmentId, slot;
    uint64_t generation;
};
// Resolve against local mapping, validate bounds/generation.
```

跨进程 atomics 必须确认平台与实现支持 address-free、lock-free 的相应原子类型及 alignment/lifetime；C++标准不能给出所有平台共享进程映射的统一保证。futex 共享/私有模式也必须匹配；不能假定 atomic wait/notify跨进程可用。

### 3.2 Fixed slots vs byte ring vs chunk pool

| 模式 | 布局 | 成本 |
| --- | --- | --- |
| 固定 slot | 每项固定容量 | 简单，可能浪费空间 |
| Byte ring | length + payload + padding | 需处理 wrap、半写 frame |
| Chunk pool | descriptor + payload | 多消费者寿命与 crash 回收 |

claim → encode → commit；发布前帧不允许被读。Byte ring 需padding/wrap 标记、长度校验和generation。Producer 中途退出时，不能将未完成 frame 当作有效数据。Control plane 负责mapping、heartbeat、ownership 与版本；data plane 只执行必要读写。

### 3.3 Zero-copy 的真正成本

直接 encode 到共享内存避免应用 buffer 的一次 copy，但没有消除 NIC DMA、cache line ownership transfer、TLB miss 或远端 NUMA 访问。对于小消息，复制到本地 state 可能比追踪跨核共享指针更便宜。Aeron IPC 通过共享 publication log 读写，Media Driver 负责控制与进度，而非每条 IPC payload 的中转。

iceoryx 类 chunk loan 模型适用于大 payload；Chronicle Queue 类 mapped log 侧重历史记录。

### 3.4 Crash、reclamation 与故障域

使用 refcount、cursor、epoch 或 owner ACK 回收。进程死亡可能留下未归还的 loan；heartbeat 只能怀疑故障，不能撤销旧进程的 writable mapping。需要确认死亡/隔离，或者用新generation + 独立区域防止复用冲突。不要让 shared pointer 穿过异步队列后失去所有权。

问：IPC zero-copy 是不是一定比 socket 快？ 不是。测 payload size、NUMA locality、reader count、copy 与 loan、page fault、slow reader、crash/restart；区分 hot-path latency 与进程恢复。


### 3.5 一个可恢复的共享内存协议需要哪些元数据

Segment header 可包含 magic、ABI/schema version、segment generation、容量、slot size、owner incarnation 和初始化状态。新进程只有在 header 完整发布后才连接；不能看到文件存在就假设初始化完成。Offset 运算应先验证 `length <= segmentSize - offset`，避免 offset+length 溢出。

控制面先建立映射、认证和初始快照，数据面再进入 READY。若 writer 重启，应以新的 incarnation 区分旧缓存消息。Segment 重用时 generation 检测 stale handle，但不能让仍存活的旧 writer 失去写权限；需要进程隔离、确认退出或新区域切换。

### 3.6 Copy 与 loan 的取舍可以量化

64B 订单复制到 owner 私有缓存通常成本可控；几 MiB snapshot 则可能值得 loan。Loan 延长共享 chunk 生命周期，最慢 reader、refcount 争用、crash recovery 和 pool 耗尽都进入系统设计。避免一次 memcpy 的收益必须覆盖这些成本。

建议分别测：同核、同 NUMA 跨核、跨 socket；1/4/16 readers；64B/256B/4KiB payload；hot/cold cache；reader 暂停及崩溃。验证吞吐和 p99.9 的同时记录 pool oldest-loan age。若平均 loan 生命周期为 2ms、速率 100k/s，平均在途已约 200 个，不能只用正常 p50 配置 pool。

### 03 · 面试、笔试与 OA

共享内存与所有权Zero-copy 的价值是避免某条复制路径，不是消除 cache line transfer。跨进程不能传裸指针；offset 加 generation 只能识别 slot，不能撤销旧 writer 的访问权。把数据面和控制面分开。

#### Q1　为什么 mmap shared memory 不需要每条消息 syscall？

参考回答　建立映射后普通 load/store 即可访问共同物理页。首次 page fault、cache coherence、TLB 和调度仍然有成本；唤醒或控制操作也可能需要 syscall。

#### Q2　为什么共享内存 atomics 不能直接假设可移植？

参考回答　ISO C++ 并不为所有跨进程映射提供完整的统一协议保证。需验证平台、实现、对齐、lock-free/address-free、对象生命周期，以及映射恢复和进程死亡处理。

笔试 / Worked example

#### 两个进程分别映射 segment 至 0x100000 和 0x900000。对象 offset=0x480，传递 A的指针会怎样？

A 地址为 0x100480，B 应通过本地 base+offset 得到 0x900480。另验证 generation、长度、权限和溢出；旧 handle 不应指向复用后对象。

OA / Implementation exercise

#### 设计 fixed-block pool：allocate、resolve、release，返回 {index,generation}。

free list 由单 owner 管理；验证 index 和 generation；只有所有使用方完成后才可归还。allocate/release O(1)，空间 O(C)。测试 stale handle、double release、pool full；generation wrap 与 crash recovery 另定义协议。


## 04 | Backpressure / Flow Control / Batching

设计问题：系统超载时，如何保护业务语义和 tail latency，而不是隐藏积压？

### 4.1 容量与排队

λ 为到达速率，μ 为处理速率；持续 λ ≥ μ 时不能依靠有限 buffer 保持稳态。稳定系统 Little's Law: L = λW。服务时间有长尾时，平均速率相同也可能有很不同的排队表现。简单 fluid 模型：burst 3M/s，μ=1M/s，持续10ms，产生 20,000 条积压；正常 λ=0.5M/s 时需 40ms 清空；burst尾部排队约 20ms（忽略其他开销）。

容量足够不代表延迟满足 SLA。

### 4.2 Push、Pull、Credit

TCP receive window 保护接收缓冲，不表示业务处理完成；congestion window 限制网络拥塞。Aeron UDP 使用 receiver status/position/window 反馈并控制发送位置；慢 receiver 可能限制publication。

Kafka producer本地有界 buffer 与 broker fetch/consumer lag 分离；ZMQ HWM 依 socket pattern 发生阻塞或丢弃；Solace Direct 与 Guaranteed 采用不同交付策略。Credit window W需覆盖有效反馈延迟和目标吞吐，过大也会隐藏积压。

| 业务数据 | 过载策略 |
| --- | --- |
| 全量报价 | per-key conflation，验证 freshness |
| Order book delta | 检测 gap / replay / snapshot |
| 未接受新订单 | 明确拒绝或 admission control |
| Fill、已承诺 reserve | 不丢；可靠保存及恢复 |
| Monitoring | 采样或 best-effort |

### 4.3 Batching 与 duty cycle

每条平均 CPU 成本 C_e + C_f/B，但单条消息延迟仍含 batch 收集、排队和处理。优先opportunistic batch；低负载有最大等待上限。Group commit 将 sync cost 分摊而非减少每条消息所等的真实同步时间。

```
size_t async_run(size_t budget) {
    size_t work = 0;
    while (work < budget) {
        if (!pending) pending = input.try_pop();
        if (!pending) break;
        if (!output.try_push(*pending)) break;
        pending.reset(); ++work;
    }
    return work;
}
```

示例只转发不可变消息；真实业务处理需要避免重复副作用，pending 为易失状态，进程恢复依赖日志或可重试上游。

### 4.4 依赖等待与隔离

Pricing 可以应用所有增量后只发布最终报价；Risk 不一定能合并中间状态（中间 limit violation可能重要）。独立 destination cursor、有限 pending 和 journal-backed replay 隔离慢consumer，但关键依赖仍须限制admission。

若所有输入在同一序列域，ready=min(input, dependency, commit)，且需要证明 skipped/processed 前缀和可访问的历史状态。 问：如何确定 queue size？ 由 burst envelope、允许等待时间及降级策略反推；不能只看内存。测试 open-loop、coordinated omission、queue age、部分 fan-out、replay 并发。


### 4.5 背压是业务决策，不只是 retry 一个 API

对未被接受的订单可以明确 reject；对已承诺成交不能静默丢弃。对完整报价可以覆盖旧状态；对 book delta 必须先完整应用或从可靠来源恢复。每个有界队列都应有自己的饱和动作，以及能否将未完成工作交给持久日志的定义。

| 层次 | 可以测什么 | 满了以后必须回答的问题 |
| --- | --- | --- |
| Admission | offered/admitted/rejected rate | 是否已对客户作出承诺？ |
| Producer queue | depth、oldest age | 请求是否还可撤回？ |
| Transport | window、send backlog | 重试会不会复制业务请求？ |
| Consumer | apply lag、in-flight | 能否从权威日志补齐？ |
| Storage | written/durable lag、free bytes | 哪个 commit boundary 必须冻结？ |

### 4.6 Feedback delay、信用窗口和恢复流量

简化模型中，窗口至少约为 rate × feedbackDelay。若 2M events/s、反馈延迟 50µs，平均需要约 100 个 event 的窗口才能覆盖飞行中的数据；这不是处理突发的完整容量。若反馈来自业务完成而非网络收包，磁盘停顿或长计算会扩大反馈延迟。

Replay 与 live 共用下游容量时，应给 live 保留预算，同时保证 replay 的有效 apply rate 大于新增 backlog 速率。过小的 replay budget 可能永远追不上，过大又会拖慢正在交易的实例。监控净追赶速度及预计追赶时间；不要只展示 replay read MB/s。

### 4.7 排队尾延迟与测量误差

Little's Law 关联稳定系统的长期平均量，不能直接算 p99.9。`p99(A+B)` 也不能一般地用 `p99(A)+p99(B)` 代替。应记录端到端事件和阶段耗时，分析相关性，例如 GC、CPU 抢占或磁盘停顿是否同时拉长多个阶段。

Closed-loop 客户端在系统变慢时也减慢发请求，会隐藏本应排队的事件。Open-loop 实验应按计划发送时间计算延迟，并单独记录发生器自身无法按时发送的负载，避免把压测器瓶颈误判为系统稳定。

### 04 · 面试、笔试与 OA

容量、排队与流控吞吐是 service capacity，延迟还取决于排队和突发。不要通过扩大 queue 掩盖 overload；必须同时测 oldest event age、拒绝、丢失与恢复时间。Business conflation 需要语义证明。

#### Q1　为什么 utilization 接近 100% 时尾延迟恶化？

参考回答　任何 burst 或服务时间波动都难以被剩余容量吸收。有限容量可能产生拒绝或反压。Little’s Law 只描述稳定系统的长期平均，不直接计算 p99.9。

#### Q2　什么时候 batching 反而增加延迟？

参考回答　强制等待 batch 填满会增加等待时间，尤其低流量。Opportunistic batch 摊薄固定成本但不等满；限定预算以避免其他 source starvation。

笔试 / Worked example

#### 正常流量 0.5M/s，服务 1M/s，突发 3M/s 持续 10ms。积压、尾部等待、清空时间？

积压 (3-1)M×0.01=20,000；FIFO 尾部等待约 20ms；恢复常态后净清空 0.5M/s，约40ms。假设无初始积压、恒定服务、无丢包。

OA / Implementation exercise

#### 实现多源 bounded round-robin poller，支持预算和 pending event。

每次最多处理 B 条，每轮保留 nextSource；output full 时保留已取出的 pending，不重复业务更新。每条 O(1) 均摊不含空队列扫描，空闲最坏 O(S)；测试高低流量混合、下游 full 和shutdown。


## 05 | TCP / UDP / Multicast / RDMA

设计问题：传输可靠性与业务可靠性在什么边界分离？

### 5.1 TCP / UDP / Multicast

TCP 是连接内有序 byte stream，应用必须 framing，处理半包、粘包、reconnect；TCP ACK 不是业务 ACK。可发送窗口近似 max(0, min(rwnd,cwnd) - bytes in flight)。TCP HOL 会阻塞后续字节；TCP_NODELAY 可避免Nagle 相关等待，但不是所有 tail 问题的解法。

UDP 保留 datagram 边界，无内建可靠排序；MTU 1500 时普通IPv4 UDP payload 上限 1472 bytes（无额外头）；避免 IP fragmentation。Multicast 让多个 receiver 共享网络分发，A/B feed 可 first-arrival 去重；MDC unicast fanout 不等于网络 multicast。

| 传输 | 优点 | 应用层责任 |
| --- | --- | --- |
| TCP | 有序可靠 byte stream | framing、session recovery |
| UDP | datagram、低协议开销 | gap、dedup、重传 |
| UDP multicast | 高效一对多 | receiver-specific recovery |
| Reliable UDP | 位置、反馈、重传 | 历史 replay、业务确认 |

### 5.2 Kernel bypass 与 NIC

Onload 加速 socket API；ef_vi 提供更低层 descriptor/event 接口；CTPIO 是支持的 NIC 上的cut-through transmit 路径，必须处理 fallback/失败。DPDK 提供 poll-mode driver 与用户态buffer 管理，适合 run-to-completion 或 pipeline。

实际延迟取决于 NIC、CPU、firmware、driver、RX/TX ring、NUMA 与 cache。RSS/RPS/RFS/XPS、IRQ affinity、busy polling 应根据硬件验证，避免迁核及共享资源干扰。

### 5.3 RDMA 模型

RDMA 使用 PD/MR、lkey/rkey、QP、WR 和 CQ；SEND/RECV 需要 receiver buffer，WRITE/READ 可访问已注册远端内存（受权限限制）。RC、UC、UD 具不同可靠性语义。RoCE/InfiniBand/iWARP 具有不同网络依赖。

远端 ring buffer 的 payload/commit marker 顺序必须符合 RNIC、QP、平台和内存同步规则，C++ atomic fence不能单独保证远端可见或持久化。Completion 不是 remote business apply，更不是 quorum。

### 5.4 Recovery ladder

A/B 冗余掩盖单路径丢包 → 传输重传 → 历史 incremental replay → snapshot rebuild → 业务reconciliation。独立故障概率的乘积只在独立假设下成立，共享 NIC、交换机、CPU 等会产生相关故障。可靠 UDP 的有限重传窗口也不能取代持久日志。

问：为什么 HFT 不全部使用 RDMA？ 它降低某些传输路径成本，但引入注册内存、权限、远端可见性和故障恢复复杂度。选型需要在真实拓扑测量 packet-to-book、loss repair、RTT、CPU 和tail。

### 5.5 实验：网络恢复成本与测量边界

| Scenario | 观测点 | Expected invariant |
| --- | --- | --- |
| A 路单包丢失、B 路正常 | first-valid arrival、arrival skew | 输出连续，不必 replay |
| A/B 同时丢包 | gap timer、replay request、catch-up | 不跳过 incremental |
| TCP reset after write | session seq、request ID、venue status | 不凭 socket error 决定订单失败 |
| RDMA sender completion | CQE、remote consumer watermark | 不将 CQE 当作业务 ACK |
| NIC 或 CPU stall | RX ring occupancy、drop、duty cycle | 对应数据域 stale，不误报ready |

对比 packet timestamp →decoder → book update →strategy → TX timestamp；硬件时间戳与TSC 必须校准。一个 64B payload 的线速传输时间不是端到端延迟，还包括 Ethernet overhead、交换机、NIC DMA、队列和 CPU。

A/B feed 的价值在于降低单路径故障后恢复工作，而不是假设两路永远独立。


### 5.6 网络恢复与交易恢复分别解决什么

TCP 重传丢失的字节；venue session replay 恢复连接前后的协议消息；OMS reconciliation 核对外部订单和成交。这三层互相补充。新 TCP 连接建立成功，不证明旧连接上最后一个订单没被执行。

UDP multicast 的优势在于交换机复制一次发布给多个接收端。跨机房转发、订阅筛选和可靠历史一般还需 gateway 或 broker。MDC unicast 会按 destination 发送，出口带宽随接收目标增加。以 500MB/s 原始流发往 8 个 unicast destination，发送 payload 带宽理想值约 4GB/s，已超过 25Gbps 的 3.125GB/s 原始比特率上限。

### 5.7 RDMA 的四个不同完成边界

本地 WR completion、远端内存可见、远端 application apply、远端持久提交是不同事实。RC transport 也不替应用管理远端 ring 的 slot ownership、generation 和重连后未知结果。RKey 是访问授权的一部分，不能代替业务 fencing。

选择 RDMA 前先定位成本：如果瓶颈是单 writer 的风险计算、全局顺序或外部 RTT，换 transport 可能不解决主约束。原理置信度高；具体 RNIC ordering、flush 和平台同步规则属于实现条件，必须按设备和 API 验证。[L1]

### 05 · 面试、笔试与 OA

网络传输与恢复层次TCP 的可靠性是连接内有序字节，UDP 提供 datagram 边界但不保证交付。交易协议会在网络之上定义自己的序号和 recovery。Kernel bypass 改变数据路径，不改变业务 ACK 语义。

#### Q1　TCP ACK、FIX ACK 和业务 commit 有何区别？

参考回答　TCP ACK 表示对端协议栈确认字节；FIX 会话控制与业务 Execution Report 是不同消息；业务 commit 取决于权威状态和持久化协议。断连后仍需 session recovery、业务去重和对账。

#### Q2　RDMA completion 能否作为远端业务成功的证明？

参考回答　不能。CQE 的语义取决于 verb 和 transport，通常不证明远端应用已经消费或持久化。必须建立独立的远端应用确认，并按 RDMA ordering 规则发布描述符。

笔试 / Worked example

#### 25Gbps 链路，RTT 10µs，忽略头部。BDP 是多少？100km 光纤的传播 RTT 下限？

25e9/8×10e-6=31,250 bytes。光纤约 2e8 m/s，100km 单向约 0.5ms，RTT 约 1ms。窗口还要覆盖实际 feedback 延迟；不能把线速传输时间当作端到端延迟。

OA / Implementation exercise

#### 实现 A/B packet merger，按序应用，同一 seq 首个合法包获胜。

参考附录 C reorder window；先验证 channel/session epoch 和包内容，再缓存后续 seq。重复忽略，gap 触发恢复；窗口溢出不能静默跳过。测试 A/B overlap、双路 gap、冲突payload。


## 06 | ZeroMQ / Nanomsg / NNG

设计问题：轻量 brokerless messaging 能解决什么，又有哪些必须由应用实现的可靠性？

### 6.1 Architecture

ZeroMQ (libzmq) 的 Context 管理 I/O thread 与资源；多数传统 socket 有线程归属，不能随意跨线程共享。内部per-peer pipe、mailbox、load balancer 与 fair queue 实现异步分发。inproc同 context 内通信；Linux ipc 通常使用 Unix domain socket，不是直接 shared-memory log；tcp 使用 ZMTP framing。

Socket send 成功通常是本地接受，不表示远端处理。

| Pattern | Semantics / 陷阱 |
| --- | --- |
| PUB/SUB | 前缀订阅，slow joiner，可能丢 |
| PUSH/PULL | 分发工作，不是业务 key sharding |
| REQ/REP | 请求响应状态机，重试须去重 |
| DEALER/ROUTER | 异步路由，routing ID 非 business ID |
| XPUB/XSUB | proxy、订阅传播 |

### 6.2 HWM 与 slow joiner

HWM 通常按 peer/queue 约束，实际行为由 socket 类型决定；PUB 常丢慢订阅数据，PUSH 等可能阻塞或EAGAIN；不能把所有类型统一成可靠 backpressure。XPUB_NODROP 等配置改变部分语义。CONFLATE 不是per-key conflation；不能直接用于多 instrument incremental 流。

订阅异步建立，不应依靠 sleep 解决 slow joiner；采用 snapshot + replay/sequence 和明确readiness。

### 6.3 Zero-copy 与 NNG

ZeroMQ 外部 buffer 发送可通过释放回调避免一次 copy，但回调线程与时间不受业务线程控制；pool 必须管理寿命，不能长时间占有 NIC RX buffer。Nanomsg 的后继 NNG 提供 protocol patterns、AIO 与 context 等抽象；cooked REQ 重试仍可能导致重复外部请求。

NNG 与 libzmq 的订阅、重试及 HWM 行为要按具体版本核实，不应视为 API 等价。

### 6.4 HFT 候选架构

适合轻量 control、工具、非持久分发或定制数据路径；对于要求可靠历史、统一序列及 HA 的交易业务，需额外journal、business sequence、ACK、dedup、snapshot、fencing。Aeron transport 的 shared log、位置和反馈机制更接近 sequenced live stream；没有统一负载下的绝对性能排名。

```
Producer → ZMQ PUB → Live consumer
         └→ authoritative log → Replay
Consumer joins live; merge history with source epoch + seq.
```

问：为什么 reconnect 不等于 recovery？ socket 重连恢复传输路径，不会恢复所有历史业务事件。测 slow joiner、HWM、reconnect、重复 REQ、fanout，以及 callback lifetime。


### 6.5 REQ/REP 的便利和 DEALER/ROUTER 的责任

传统 REQ/REP 约束请求与回复的交替。超时、重连和多在途场景容易让应用状态与 socket 状态不同步。DEALER/ROUTER 提供更灵活的异步路由，但应用要管理 correlation、超时、连接 incarnation、重试及响应缓存。Routing identity 只能找到通信对端，不能作为跨进程重启稳定的订单身份。

`zmq_send()` 成功不能取代业务确认。对 Reserve 的重试使用同一业务 ID，服务端记录参数指纹和已提交结果；不能用重新创建 socket 的方式消除业务结果不明。

### 6.6 组合 Solace、ZeroMQ 和 gRPC 的正确边界

三者都提供通信相关能力，但抽象不同。常见 gRPC runtime 使用 HTTP/2 transport；不能把 Solace topic 填进 gRPC channel 就获得原生适配。ZeroMQ socket 也不会自动把 Solace 当作底层 transport。可以建立 bridge，或让公共 IDL 生成不同 adapter；这仍是需要实现和运维的系统。

Bridge 的最小持久状态包括 source lineage/cursor、目标确认位置、稳定 event ID 和重试结果。存在两个提交系统时，通常会产生重复窗口；若目标接受后 bridge crash，再读源记录就可能重复。单向 bridge 应限制回流并标注 origin，防止消息循环。

选型意见：若已使用 Solace 解决 broker 路由与企业治理，优先补齐业务 runtime 合约；只有测量和业务边界支持时才增加第二种 transport。对同机极热路径，可以在同一业务 API 下使用 SPSC/Aeron adapter。[Z1][G1][S1]

### 06 · 面试、笔试与 OA

ZeroMQ / NNG 的模式与限制PUSH/PULL 的工作分发不等于按 key 分区；PUB/SUB 的连接和订阅传播是异步的。需要业务可靠性时，构建稳定 ID、snapshot/replay 和应用级 ACK，而不是依赖 HWM 调整。

#### Q1　PUB send 成功后 subscriber 一定收到吗？

参考回答　不一定。slow joiner、HWM、连接断开和订阅条件都可能影响接收。ZeroMQ 不提供通用持久化历史；不同 socket 模式的 HWM 行为不同。

#### Q2　为什么不能让多个线程随意共用一个普通 ZeroMQ socket？

参考回答　Context 可共享，但普通 socket 具有线程使用约束。建议每个 owner 使用自己的socket，跨线程通过 inproc 或队列交接。个别线程安全 socket 类型需按具体 API 确认。

笔试 / Worked example

#### 三个下游分别能处理 1M、0.8M、0.2M/s，上游发布每个订阅者都需要的 0.6M/s。第三个积压速度？

0.4M/s。若每条 128B，积压约 51.2MB/s。提高 HWM 只是延后饱和；需丢弃允许丢的数据或通过独立可靠 log 恢复。

OA / Implementation exercise

#### 设计 request/reply retry adapter：超时重发同一个 RequestId。

服务端维护 ID→fingerprint/result；权威提交后重试返回原结果。区分 transport route ID和业务 ID。平均 O(1) hash 查找，空间按 retry horizon 限制；测试 ACK lost、冲突 ID、重连。


## 07 | Aeron Transport Architecture

设计问题：Aeron 如何利用 term log、publication/image 和 Media Driver 实现低延迟 IPC/UDP？


[FIGURE:aeron]

### 7.1 Components 与流身份

Client Conductor 管理 async registration、resource lifecycle；Media Driver 由 Conductor、Sender、Receiver 等 agent 构成，CnC 共享内存含控制 buffer、counters、errors。

Publication 由 Channel、Stream ID、Session ID 等标识；Subscription 可含多个 Image，每个Image 有独立序列/position。多个 Image 的顺序不等于全局业务顺序。注册 ready、isConnected 与 business ready 不同。

### 7.2 Three-term log

三块 cyclic term buffer + metadata；active term 轮换、旧 term 清理。Position = termCount× termLength +termOffset（需处理 termId wrap/合法范围）。数据头通常 32 bytes、frame 32-byte alignment，位置包含header/padding。

Term boundary 使用 PAD；ADMIN_ACTION 可触发重试。Publication position 是 byte position，不是业务消息计数。 ConcurrentPublication 支持多 writer claim，可能出现未发布gap；ExclusivePublication 单 writer 简化 fast path。

offer 复制 payload 到 log；tryClaim 直接在预留 frame 中encode，单 frame 最大 payload 受MTU 限制；commit 发布，abort 填充。绝不能长时间持有 claim；driver 的unblock 不是业务恢复机制。

```
// Illustrative legacy-style API; check the chosen release.
auto rc = publication.tryClaim(encodedLength, claim);
if (rc > 0) {
    encodeSbe(claim.buffer(), claim.offset());
    claim.commit();
} // else handle backpressure / admin action / disconnect
```

### 7.3 Polling、fragmentation 与进度

offer 可分片较大的消息；poll 处理 fragment，需 assembler 或应用 framing。controlledPoll 的ABORT 不推进当前 fragment；COMMIT/CONTINUE/BREAK 控制 cursor/duty cycle，但不能撤销 callback 已完成的业务副作用。

跨异步边界复制或转移拥有的 buffer，避免引用 term 被复用。

| Counter / position | 意义 |
| --- | --- |
| pub-pos / pub-lmt | 本地发布进度与 limit |
| snd-pos / snd-lmt | sender progress / window |
| rcv-hwm | 最大观察到的 receive position |
| rcv-pos | 连续重建位置 |
| sub-pos | subscription 消费进度 |

这些 counters 可能采样，具体名称与更新方式随版本变化。

### 7.4 Deployment / benchmark

Driver threading 可 dedicated、shared/network shared 或 invoker（视实现）；busy spin 与资源占用需权衡。Term memory 约三倍 term 长度/独立 log，加 metadata，IPC subscriber 共享同一个 publication log。

评估 MTU、term length、publication count、fragmentation、claim latency、NUMA。问：offer 成功等于durable 吗？ 不是，只是相应本地 publication 成功；Archive 和 Cluster 才承担其他可靠性职责。


### 7.5 从 offer 返回值建立发送状态机

| 返回类别 | 应用动作 | 不能推断的结论 |
| --- | --- | --- |
| 正 position | 本次 payload 已进入本地 publication | 对端应用成功或持久化 |
| BACK_PRESSURED | 保留 owned payload，稍后在预算内重试 | 可以丢失已承诺业务 |
| NOT_CONNECTED | 根据 readiness、期限和恢复协议处理 | 旧请求从未送达 |
| ADMIN_ACTION | 在后续 duty cycle 重试 | 必须重新分配业务 ID |
| CLOSED / MAX_POSITION_EXCEEDED | 停止该 publication，按生命周期处理 | 业务状态已经自动恢复 |

返回常量及合法长度必须按所用 C/C++/Java 版本确认。发送 adapter 应区分“本次明确未接受”和“更高层操作结果未知”；不能把 transport 重试与业务重新执行合并。[A1]

### 7.6 poll 预算、fragment 和业务提交

Fragment assembler 只重组 transport message，不提供 durable business apply。若 callback 先更新 exposure、下游 queue full 后返回 ABORT，下一次重复 callback 可能再次更新 exposure。可先验证输出容量，或把业务转换与 pending result 纳入一个单写者状态机，再由稳定 ID 抑制重复。

传给 callback 的 buffer view 不能在 poll 后任意保存。需要异步处理时，复制到 owned buffer 或使用明确的 loan 协议。`tryClaim` 返回的区域也应在极短范围内 commit/abort；不能拿着 claim 等外部 RPC。

### 7.7 以资源模型配置 term buffer

若 100 个独立 log 各用 16MiB term，三个 term 约占 4.69GiB，不含 receiver image、metadata 和其他 buffer。更大的 term 可能增加可用窗口，也增加内存占用、清理与 cache/TLB 压力。Publication、session 和 image 数量是容量模型的一部分。

调优顺序建议：先查应用 lag 与 driver duty-cycle gap，再查 MTU、window、term 配置，最后评估线程与 NUMA。盲目扩大 term 或 receiver window 可能只是延后出现背压。

### 07 · 面试、笔试与 OA

Aeron 数据路径IPC reader 直接读共享 publication log；UDP receiver 构造对应 image。Term position 是字节位置，包含 header、padding 和 alignment；不能与业务序号混用。offer 接受不是remote ACK。

#### Q1　offer 和 tryClaim 的差异？

参考回答　offer 将 payload 复制到 log，必要时分片；tryClaim 让调用者直接写单 frame 区域，并明确 commit/abort。不能跨 duty cycle 持有未提交 claim，不能让 flyweight 超过buffer 生命周期。

#### Q2　为什么 ExclusivePublication 常被用于 single writer？

参考回答　单 writer 可以简化 reservation/tail 更新，减少竞争和 publication gap。但更多publication/session 会增加 term buffer、driver 扫描和订阅端 merge 成本。

笔试 / Worked example

#### MTU=1408，header=32，payload 3000B，frame alignment=32；忽略 term-end padding。分片与 position 增量？

最大 payload 1376，分成 1376、1376、248。前两 frame 各 1408；最后 280 对齐到 288，总 position 增量 3104B。业务仍是一个 message，poll 可能观察到多个 fragment。

OA / Implementation exercise

#### 设计 transport adapter：offer backpressured 时不丢消息且不 busy retry 到饿死其他 agent。

维护 owned pending buffer，返回工作预算；成功后释放，失败按可重试/永久错误分类。控制 fragment 拼接、session epoch 和 position。测试 partial send outcome、queue full、关闭和 buffer lifetime。

#### 追问：Aeron IPC 为什么仍然需要 Media Driver？

Driver 负责 Publication/Subscription 生命周期、CnC 命令、flow control、term rotation/unblocking 等协调工作；IPC payload 的正常路径不需要 Driver 逐条转发。区分 publication tail、可读连续 prefix 和 subscriber position。想定位延迟时，分别测 offer、subscriber poll以及 driver duty-cycle gap，而不是只看 overall RTT。


## 08 | Aeron Reliability & Flow Control

设计问题：如何用有限 term window 修复网络缺口，同时避免慢 receiver 拖垮关键路径？

### 8.1 Network protocol 与 gap

SETUP 建立 Image 所需 session/term/MTU 信息；DATA/PAD 传递帧，Status Message 提供接收进度与window，NAK 请求丢失范围；heartbeat 可帮助判断尾部缺失。假设 128B frame，已连续接收 1-2，3 缺失，4-6 到达，则 rcv-pos=256、rcv-hwm=768；差 512B 表示未连续区域，不表示实际丢失 512B。

Receiver 按offset 放置数据，连续前缀才能交给有序 consumer。

重传依赖仍在可用 log 窗口内的数据；重连、进程丢失、过期历史需 Archive 或业务 snapshot/replay。

### 8.2 Flow control

发送 limit 受 receiver consumption position + window 等约束；publication 又受 sender/本地订阅进度限制。具体算法依 IPC/UDP、spy、flow-control strategy 配置。BDP 是速率 ×feedback RTT；窗口过小限制吞吐，过大积压可掩盖 latency。

25Gbps × 10µs ≈ 31.25KB 只是传播/反馈的简化窗口估算。

| Strategy | 取舍 |
| --- | --- |
| min | 慢 receiver 可限制发送 |
| max | 快 receiver 决定进度；慢者可能落后窗口 |
| tagged | 只按指定 receiver group 的约束推进 |
| untethered subscription | 符合条件可暂时离开 gating，后续重加入 |

Tagged group size 不代表 durable quorum；Archive spy/local recorder 也可能参与本地gating。MDC 允许多destination，软件 fanout 与物理multicast 的带宽/故障域不同。

reliable=false 的 gap skipping 不能替代 per-key conflation，也不适合必须完整处理的 trade increments。

### 8.3 Flow-control debugging

pub-pos-snd-pos 反映发送 backlog；rcv-hwm-rcv-pos 反映 gap；rcv-pos-sub-pos 反映应用lag。还要观察retransmit/NAK、short sends、driver duty-cycle、heartbeat、publication backpressure。

采样及各 position domain 必须匹配。对可靠 trade 流，保留 pending 与可恢复 cursor；对pricing，明确状态有效期与 snapshot fallback。 问：为何不能只用 Aeron retransmit 做恢复？ transport 只保护有限实时窗口，业务状态、已提交历史和外部执行不在其保证范围内。测试丢包、乱序、slow reader、sender crash、recorder lag；监控恢复后的business sequence，而不只是 connected。


### 8.4 一次 gap repair 的端到端时间线

接收端收到后续 frame，发现连续前缀缺口；按策略安排 NAK；发送端若仍保留该范围则重传；接收端重建连续 log；consumer poll 后应用。尾部丢失可能要靠 heartbeat/后续流量暴露，因此“平均网络 RTT 很低”不能直接推导丢包后的业务停顿很低。

Recovery latency 应分别测 gap detection、NAK delay、repair flight、rebuild、application drain。多个 receiver 同时丢失还会影响反馈和重传负载。超过可修复历史窗口时必须走 Archive/业务恢复，不能无限等 transport 重传。

### 8.5 慢 reader 隔离需要恢复协议

将 analytics reader 排除出交易 gating 集合，可保护正常交易路径；但它落后后的数据来源必须存在。若其 cursor 落到 term 被复用之前，需要 reset/replay。Untethered 不等于无限缓冲，max flow control 也不表示慢 reader 永远能补齐。

对于 Journal recorder，是否允许脱离 gating 取决于 ACK 合约。如果业务 ACK 依赖录制完成，recorder 停顿必须冻结相应提交。若录制只是可丢监控，应明确缺口。把必要 recorder 配成可无声落后的 reader，会破坏原本以为存在的可靠性。

### 08 · 面试、笔试与 OA

Aeron 流控与可靠 UDP发送窗口与接收端进度限制 in-flight 数据；receiver high-water mark 只说明观察到更远的frame，rebuild position 才说明连续可读。NAK/retransmit 不能替代历史 archive。

#### Q1　min/max/tagged flow control 应该怎么选？

参考回答　min 保护选定最慢接收者的进度，可能牺牲发送者吞吐；max 允许快者继续，慢者可能落后到无法恢复；tagged 选择参与流控的接收集合。它们都不是业务 quorum。

#### Q2　untethered subscription 能不能保证慢 consumer 不丢数据？

参考回答　不能。它允许慢本地 subscriber 暂时脱离 gating 并重新加入，可能跳过数据；必须根据应用语义进行 gap detection 或 replay。具体状态和超时依版本而定。

笔试 / Worked example

#### 每个 aligned frame=128B，输入 1M/s。发送侧和接收侧总积压上限简化为 640KiB，折算多少事件和时间？

640×1024/128=5120 events；等价输入时间 5.12ms。这是容量模型，不是实际延迟 SLA。

OA / Implementation exercise

#### 实现 gap tracker：支持 markReceived(seq)，返回 highestSeen 与contiguousReceived。

使用 bounded bitmap；只有最早缺口补齐才能推进连续前缀。区分 received 与 applied。单次标记 O(1)，推进 K 项 O(K)，均摊 O(1)；测试尾部丢失、重复、窗口满。

#### 追问：接收端 rcv-hwm 很高而 rcv-pos 不前进，如何诊断？

先确认是否同一 image、session 与采样时点。rcv-hwm 大于连续 rebuild position 可能说明有乱序或缺口；再看 NAK、重传与 receiver duty cycle。若 rcv-pos 已前进但 sub-pos 落后，问题更可能在应用消费。若 snd-pos 停滞，结合 snd-lmt、pub-lmt、发送端积压区分远端流控和本地处理。指标是诊断证据，不是单一因果证明。


## 09 | Aeron Archive & Replay Merge

设计问题：怎样让实时流拥有可定位的历史，同时明确录制、持久化和权威提交之间的差异？


[FIGURE:archive]

### 9.1 Architecture / physical log

Archive Client 发送控制请求；Conductor 管理 recording/replay session，Recorder 从 Image或本地 spy 读取frame 写 segment，Replayer 按位置读取并发布；Catalog 保存 recording metadata。

每个 recording 对应独立流历史，recordingId 是 Archive 本地标识。Local recording 可直接从本机 publication log 读取，remote recording 需要接收 UDP image。Segment 包含原始 frame/对齐/padding；使用 recordingId + position 定位，不等于业务 seq。

Segment length 和 term length 配置必须兼容。

### 9.2 Recording vs durability

普通 recording write 可进入 OS page cache。Archive file sync level 常见 0=不强制同步、1=data、2=data+metadata；catalog sync 单独配置。具体 counter 更新点、版本及存储设备保证必须验证。仅观察recording position 不足以无条件证明 power-loss durability。

应用可记录 business sequence 到 recording end position 的映射，按所选 durable/replicated/commit policy 推进连续前缀。若 64B payload + 32B header 对齐为96B，1M/s 连续 24h 约8.29TB（不含其他成本）。

### 9.3 Replay-to-live merge

Replay 可固定长度、跟随 active recording 或受上界控制；起点必须合法对齐、对应有效 frame/message。经典ReplayMerge 在兼容 session/stream/term/position 条件下利用 UDP manual MDC 让 replay 和 live 重叠，最终移除 replay destination。

不能把它当成自动业务 exactly-once 或任意流间的 merge。其他 subscription API 与IPC 支持随版本变化，应查具体发行版。

追赶时间 B/(μ-λ)，μ 必须包含磁盘、网络、decode、业务处理。若 30M backlog、3M/s replay、1M/s live，追赶约15s。Live buffer overflow 必须重新补历史，不可静默跳过。

### 9.4 Replication 与 retention

Archive 可复制 recording 到其他 Archive；本地 ID 可能不同。Replica lag 与 durable ACK 定义必须显式；两个recording 同步不等于 leader election 或 consensus。Purge 依据共同 lineage下最早仍需恢复的位置、checkpoint、replica、审计与活跃 replay；只删除符合条件的完整segment。

Disk full 时冻结提交进度，拒绝不能安全处理的新请求。 问：Archive 可以代替 Business Journal 吗？ 可以，若录制的是权威 business stream，且应用提供 commit、identity、checkpoint、HA/fencing 协议；录制原始多源行情不一定保存合并后的业务顺序。


### 9.5 Recording、durable 和 commit：三个需要独立证据的前沿

Archive 接收并写下 frame 后，业务才有可定位历史；但录制进度的具体更新时点要查所用版本。File sync level 决定请求何种存储同步，catalog 有独立配置。不要从“文件已经在目录里”推导断电级持久化，也不要从同步配置名推导所有设备都满足假设。[A2][A3]

若应用要求“已确认订单在主机丢失后仍可恢复”，本地 Archive 无法独自满足：需要另一个可恢复故障域，且 ACK 必须等待约定的复制边界。同步两个 recording 也没有自动建立 leader、合法 promotion 和外部执行权。

### 9.6 从快照到 live 的具体例子

假设 snapshot 的业务 applied seq=100，持久映射到正确 recording 的 replay start。先建立 live 覆盖或可补历史的窗口；replay 101..110，与 live 108..115 重叠。业务 merge 只应用 nextExpected；108..110 的重复须验证一致，最终到 115。若 106 缺失，不能因 live 已有 115 就直接宣布 READY。

Transport ReplayMerge 解决兼容流的 position 衔接，业务 merge 还要保护 lineage、参数、状态机和外部副作用。多个 source 的原始录制不能直接重建当年跨 source 的 first-arrival 顺序；若该顺序影响决策，就应录制 arbitration 后的权威流或完整决策依据。

### 9.7 存储与 retention 的反向依赖

删除某 segment 前，核实所有必要 checkpoint、replica、replay session 及审计需求不再引用它。业务版本不能直接与文件号比较，要经 lineage 和位置映射。只有新 snapshot 文件完整、校验成功并可靠发布 manifest 后，才能缩短旧恢复链。

Disk full 是需要演练的状态。应提前按剩余保留时间告警，并预留写入关键故障记录和恢复元数据的空间。若 spool/Archive 已经不能保护新承诺，继续接受订单会扩大无法恢复的窗口。停止新 admission 和处理已有 fill/cancel 是不同业务动作。

### 09 · 面试、笔试与 OA

Aeron Archive 与业务提交录制流是否构成 business journal 取决于是否包含权威业务输入和顺序。archive recording position、durable position、replication progress、consensus commit 不能混为一谈。

#### Q1　如何无缝从 Replay 切换到 Live？

参考回答　先保证历史 lineage、有效恢复边界及后续 live 数据覆盖；重叠按同一权威 identity去重，缺口从 journal 补齐。Aeron ReplayMerge 的 transport 合并不自动保护业务状态或外部副作用。

#### Q2　为什么 Archive replication 不等于 Cluster？

参考回答　Replication 保存副本，Cluster 还需要选举、权威日志、commit rule 和状态机。外部执行权还需 fencing。

笔试 / Worked example

#### 历史积压 30M，实时输入 1M/s，实际 replay apply 3M/s；多久追上？

净追赶 2M/s，所以 15s。若 3M/s 只是磁盘读取而业务 apply 仅 0.8M/s，则无法追上。

OA / Implementation exercise

#### 实现 replay/live merge（同一 log 的连续整数序号），重复和乱序均可能出现。

维护 nextExpected 和 bounded future map；只 apply 连续项，冲突 payload 报错；buffer overflow 触发重新恢复。参考附录 C。测试 replay/live overlap、缺口、不同 lineage。

#### 追问：Archive Replay 会不会阻塞 Live？

会有资源竞争，即使两条 publication 独立，仍可能共享 CPU、内存、NIC、磁盘和 Media Driver。录制与 replay 使用独立 cursor，限制 replay bandwidth、隔离 I/O 与核心，并在真实直播负载下测 replay apply capacity 与 live p99.9。如果 replay 速率始终不大于 live rate，扩大窗口只能延迟失败。


## 10 | Aeron Cluster / Replicated State Machine

设计问题：如何让一个权威 sequenced log 在 leader 切换时仍能保持已提交历史？


[FIGURE:cluster]

### 10.1 Cluster architecture

每个成员通常包括 Media Driver、Archive、Consensus Module、Clustered Service Container。Client ingress到 leader，leader 建立有序 cluster log，followers 复制并报告append progress，consensus 推进 commit position，service 按已提交前缀执行；leader 正常产生 egress。

Cluster log 含 application、session、timer 等事件；Recording Log metadata 与业务日志不同。Leadership term 不等于 transport term。

### 10.2 Raft 与确定性

固定 3 节点多数派为2；节点的 log up-to-date、持久 term/vote、log matching 和 commit rule共同保护历史。多数副本拥有旧 term entry 不足以直接推进 commit；当前 term entry 提交后保护其前缀。Aeron 的具体election、append、commit 和 file sync 机制应结合版本文档与故障模型，不应简单假设每次 commit 都fsync。

S(n+1)=F(S(n), E(n+1))。业务 wall clock、外部 RPC、随机数、配置和 timer 要变成可重放输入或可重建结果。Cluster service 回调中不要未经控制地执行任意外部副作用。并行计算可在外部进行，但必须由权威版本验证和原子 reservation 决策收敛。

### 10.3 Client session、retry 和 snapshot

Ingress offer 成功不是 committed。Response 丢失时，以稳定 client identity/request sequence 重试，状态机同时保存业务结果与 dedup；transaction identity 不能依赖短期session ID。Snapshot 保存状态、timer、dedup、cursor，恢复后 replay committed suffix。

Backup/standby 的日志准备不意味着 service applied 或execution ready；非投票 backup 不是自动 quorum 成员。

### 10.4 External C++ pipeline 的接入

可让 Java cluster service 承担权威日志/决策，通过 IPC 或网络向 C++ pipeline 分发已提交且可恢复的数据；不得直接把未提交 leader publication 当作权威输出。具体 C/C++ client 和 SDK 支持需检查版本。若外部 risk calculation 依赖状态版本，commit 时必须重新验证并原子reserve，避免 TOCTOU。

| 模型 | 代价 |
| --- | --- |
| 全部业务在 cluster service | 简化 RSM，计算串行容量约束 |
| Cluster authority + external C++ | 并行计算、需定义输出提交与恢复 |
| 本地 fast path + control consensus | 降低协调，需安全预分配与 fencing |

问：Raft 能防止旧 gateway 发单吗？ 不能。已提交日志一致性不自动撤销旧节点外部连接，需执行边界 fencing +reconciliation。测试 leader failover、old leader resume、unknown result 和state hash。


### 10.5 状态机和 effect executor 分离

确定性转换可表达为 `apply(state, committedEvent) -> (newState, effectIntents)`。所有副本得到相同业务状态和待执行意图；真正外部调用由受权限控制的 executor 进行。Follower 可以计算相同 intent，但不能任意对外发订单、写 DB 或重复 Reserve。

这不是简单给所有副作用加 `if(isLeader())`。旧 leader 暂停后恢复仍可能持有 socket；必须由真实执行边界拒绝旧 authority。已发送但未记录结果的工作仍需稳定身份和对账。Aeron 对自身 client egress 的角色行为，不能扩展为对所有普通 socket 的保护。[A4]

### 10.6 Timer 为什么需要进入共同历史

所有 service 按共同输入确定性调度或取消 timer；leader 负责驱动到期事件进入 log，提交后副本按同一顺序处理。Timer 注册、取消、snapshot/replay 的具体 API 行为以选定版本为准。Timer 不是硬实时闹钟，积压和选举会推迟处理。[A5]

应用 callback 要验证业务状态和 timer generation。订单已经成交后收到旧 timeout，不能把它变回 rejected。Cancel timer 与 expiry 已入日志之间可能有竞争，因此 callback 应幂等地处理“已终止”状态。Local monotonic timer 适合监控和 adapter timeout，但其私有结果不能直接改变 replicated business state。

### 10.7 接外部 Risk RPC 的完整闭环

先提交 `OrderPendingRisk(requestId)`；受控 adapter 调用 Risk Authority；结果作为 `RiskResult(requestId, reservationId, version)` 重新进入权威日志；所有副本应用同一个结果。Timeout 也必须区分“停止等待”与“确认未占用”。迟到 accepted 结果可能要求继续订单或幂等释放 orphan reservation。

可选替代：把 check-and-reserve 放进同一状态机，减少一个分布式边界；或给 gateway 安全分配可加额度。本地复制 read model 只提供观察值，不赋予 reserve authority。选择取决于共享不变量、部署耦合、时效与失败模型，而非单纯追求少一次 RPC。

### 10.8 Cluster 的容量和扩容限制

单个 committed log 的状态机转换受顺序和业务计算约束。增加 follower 主要提升容错，不自动提升同一 log 的业务吞吐。若一个事件需 2µs 串行 CPU，忽略其他成本时单 owner 上限约 500k/s；复制和响应还会减少可用预算。

分片应先找独立不变量，再确定跨 shard 额度、转移和查询语义。多个 cluster 之间没有自动的单事务或全序。把所有 risk shard 都放进一个 cluster 可以简化一致性，却也扩大了排序域与故障影响范围。[A6]

### 10 · 面试、笔试与 OA

Aeron Cluster 与 RSM复制的对象是权威有序 log，而不是所有参与者此刻的内存完全相同。业务 handler 必须确定性处理；时间、外部 RPC、配置等非确定输入应进入权威日志。

#### Q1　为什么旧 Leader 失去 quorum 还可能重复下单？

参考回答　它可能仍持有有效的 exchange session，并执行已经排队的旧意图。共识保护日志，不会自动撤销外部连接。真实执行边界要验证权限并处理未知订单结果。

#### Q2　Cluster 中 client offer 成功代表什么？

参考回答　表示 ingress publication 接受消息，不代表日志已提交、service 已执行或 client 已收到结果。重连和 retry 必须保持业务 RequestId。

笔试 / Worked example

#### 3 节点同一 lineage，当前 term 的 append positions=120、118、110，假设本地持久化符合协议。候选多数派提交位置？

118（第二大）；但必须满足 Raft 当前 term 与 log matching 规则。只凭位置大小不能推断跨 term 提交。

OA / Implementation exercise

#### 实现 deterministic reservation state machine，支持 request dedup 和 log replay。

事件序列驱动 pure-ish apply；保存稳定 RequestId、原结果、reservation 和版本。测试replay twice（从相同初始状态）、重复请求、不同 payload 冲突；不要把 toy 实现当作共识协议。

#### 追问：Cluster 外部的 Risk Agent 能直接读取 leader publication 吗？

如果该 publication 包含 speculative/uncommitted 数据，则不能将其当作 authoritative commit stream。必须建立明确 committed log export 和 lineage/position 映射，必要时在cluster 中提交外部 risk 计算的版本验证与 reservation。单纯将 order intents 经过 Raft 排序，并不能保证外部多个 risk owner 原子占用共享额度。


## 11 | Chronicle Queue & Persistent IPC

设计问题：以持久 append log 为主要通信媒介，能否同时提供低延迟 live tail 和 replay？

### 11.1 Log-first architecture

Chronicle Queue 使用 file-backed mapped storage，Appender 追加 document、Tailer 按独立cursor 读取；Wire/Bytes 处理编码，RollCycle 和索引管理文件历史。Live 与 replay 使用同类读取路径，不一定需要专门merge。

核心生态以 Java 为主，非 Java SDK/商业复制能力应按产品版本核实。多个 appender 的写锁和publication ordering 不是天然 lock-free。DocumentContext 的正常完成与异常 rollback 需要按 API 正确处理。

### 11.2 Index、rotation、durability

滚动文件（常见 .cq4）及 metadata，index 通常编码 cycle/sequence，不能假设永远 index+1连续跨 cycle。Sparse index 定位附近记录再扫描。Mapped write 可能触发 page fault、allocation、dirty throttling；热路径写入通常是内存访问，但绝不意味着持久化。

需要配置正确的同步策略及独立目录 metadata 保护。

| 与 Aeron Archive 比较 | Chronicle | Aeron + Archive |
| --- | --- | --- |
| live/replay | 同一 log/tailer | live transport 与历史录制分离 |
| 慢 reader | retention/存储压力 | transport gating 与历史恢复 |
| 写入路径 | mapped file | publication log + recorder |
| 业务 HA | 另行定义 | Archive replication 或 Cluster |

### 11.3 可靠 mapped record

Header 至少需 length、type/version、seq、generation、CRC、payload。Release/acquire 可以发布完整record，但不保证 storage ordering；断电后完整校验与 committed prefix 不一定一致。恢复只能截断未提交损坏尾部；已提交数据损坏须从副本恢复。

Named tailer 的 cursor 并不天然与业务 state 原子提交。将 state + next cursor 放入同一checkpoint。

### 11.4 容量与写入隔离

若 append 800MB/s、writeback 600MB/s，10s 新增约2GB dirty backlog。独立 journal thread、preallocation、pre-touch、磁盘隔离只能减轻而非消除争用。若 reader 0.8M/s 而writer 1M/s，128B 记录每分钟新增约1.536GB lag。

监测 dirty/writeback、fault、rollover、oldest required segment、durable lag。 问：为什么log-first 仍需要 backpressure？ 慢 reader 不必直接 gating producer，但 retention、disk capacity 与业务 freshness 有限。

对严格 sub-µs hot path 优先测内存队列，而非无条件采用 mmap journal。


### 11.5 Log-first 的价值与隐藏成本

Chronicle Queue 的 reader 直接 tail 同一历史，省去 live/replay 两条路径的部分切换复杂度。但 mapped file 的首次触页、rollover、dirty throttling 和底层存储停顿仍可能影响 writer。其“像读内存一样访问”的 API 不能替代 durability 合约。[C1]

一个 tailer 落后一天时，保留空间、文件数、索引和恢复速度都必须允许。Named cursor 只是读进度，不能与订单状态原子性划等号。若同一 event 导致 DB 更新，应在 DB transaction 中一起记录 event identity，或使用可恢复的单写者日志模型。

### 11.6 比较时统一完成语义

不能用 Chronicle append 到映射页的耗时，比较 Aeron remote round trip 或 Kafka replicated ACK。至少分开测本地可见、远端消费、断电持久、复制提交四组。固定数据 schema、消息大小、并发、存储设备和缓存状态；还要报告正常路径与 rollover/restart 时的尾延迟。

### 11 · 面试、笔试与 OA

Persistent IPC 与 Chronicle Queue log-first 设计让 reader 同时消费实时和历史数据。与环形 transport log 相比，retention 成为主要资源约束；慢 reader 不直接阻挡 append，但会产生磁盘和内存压力。

#### Q1　mmap 写日志为什么可能产生很大 tail latency？

参考回答　首次写页可能 page fault；脏页写回、文件扩展、内存回收和 I/O error 都可能进入写线程关键路径。需预分配、测量资源竞争并隔离 journal agent。

#### Q2　named tailer 的 index 是否等于业务 checkpoint？

参考回答　不是。业务状态与恢复 cursor 必须处于同一一致恢复边界。提前保存 index 可能丢业务更新，滞后可能重复执行。

笔试 / Worked example

#### 写入 800MB/s，后台持续写回 600MB/s，10s 后增加多少 dirty data？

约 2GB（十进制）。实际系统可能提前 throttle，因此是积压模型，不是对 Linux dirty limit的预测。

OA / Implementation exercise

#### 设计可扫描的 append-only record reader，检测 truncated record、非法长度、checksum 错误。

逐条解析 header，先检查剩余长度和上限，再验证 checksum。已提交区域损坏必须报错；只有未提交尾部按协议处理。扫描 O(total bytes)，固定额外内存。


## 12 | Kafka Architecture & Internals

设计问题：Kafka 的持久分区日志怎样提供大规模历史分发，为什么不能简单视为低延迟SPSC 的替代品？

### 12.1 Broker / partition / segment

Topic 分为 partition，partition 内有权威 append order，无跨 partition 全序。Key routing 可按 account/order/instrument 分片，增加 partition 可能改变映射，必须设计 state migration。

Broker 处理 network/request queue、replication、log manager、group/transaction coordinator；KRaft controller 管理metadata quorum，与普通 partition replication 不同。

RecordBatch 包含 base offset、CRC、timestamps、attributes、producer identity/sequence等，可压缩；segment .log、.index、.timeindex 等用稀疏 offset/time 索引定位。Offset 是逻辑record 位置，不是 byte offset；compaction/control/transaction 等可能造成可见 offset gap。

### 12.2 Producer and consumer data path

Batch size 与 linger 控制聚合，更多 partition 可能降低每 partition batch density。Producer enqueue 成功不等于 delivery ACK。Buffer full 需 backpressure；librdkafka 有后台发送和delivery callback。

Consumer pull/long poll 由 fetch.min.bytes、fetch.max.wait.ms 等影响；max.poll.records 不等于单次网络 fetch。Page cache 有利于 sequential write 和最近数据读；符合条件的 plaintext路径可使用 sendfile/transferTo，TLS/转换可能改变路径。

### 12.3 Consumer group 与 offset

同一个普通 consumer group 内一个 partition 同时由一个成员消费；不同 group 独立读取。Rebalance 后需要恢复 state/cursor，旧 worker 的外部副作用还需 fencing。Committed offset通常是下一条读取位置。

并行处理只能提交连续且可恢复的完成前缀，不能提交 max completed；对于有 gap 的 offset，跟踪实际 delivered sequence 与 fetch boundary。

| 机制 | 不能保证 |
| --- | --- |
| Offset commit | 外部 DB/交易所已更新 |
| Retention | 等待所有 consumer ACK |
| Compaction | 完整增量历史/全局一致快照 |
| Consumer group | 外部写入权限 fencing |

### 12.4 HFT 集成

Kafka 适合 trade capture、audit、PnL、analytics、研究及部分毫秒级 risk。用 journal-backed bridge 将权威事件异步发布；broker delivery ACK 后推进 bridge cursor，crash 后可能重复，需要稳定业务 ID。

不能把 Kafka offset 当成跨 partition business version。状态更新应在业务 commit 后再推进相应 offset。监控 producer queue、broker request latency、partition lag、retention 和rebalance。

问：为何不用 Kafka 作为所有pricing IPC？ Broker、batch、fetch、序列化和持久日志引入额外边界；对于微秒级路径需比较真实 end-to-end SLA，不应凭产品标签决定。


### 12.5 Cluster 不是一个所有消息串行经过的单进程

Kafka cluster 是多个 broker 的逻辑集合。Producer 先获得 metadata，再与目标 partition leader 通信；consumer 通常向所分配 partition 的相应 broker fetch。不同 partition 的 leader 可分布在不同节点。KRaft controller 维护集群 metadata，不是每条业务 record 都经过的全局数据转发点。

扩容 broker 不等于自动把单个热点 partition 并行化；同一 partition 仍有其顺序和 leader 约束。Topic/partition 增加带来元数据、文件、复制和批次密度成本。工程上应结合 key skew、consumer 并行度和恢复时间选择，而不是只按平均 MB/s 配置。[K1]

### 12.6 Retention、compaction 与订阅不是一回事

Retention 决定历史保留范围，通常按 segment 处理，不能理解为严格逐条按时删除。Compaction 按 key 逐步清理旧版本，offset 不重新编号，且不会立即只剩一条。Tombstone 的保留与 consumer 离线窗口影响能否正确恢复删除状态。

普通 consumer group 的 regex subscription 匹配 topic 名，不是 broker 按每条 payload 或 instrument 动态过滤。不同 group 独立读历史；同 group 通常按 partition 分工。把每个 instrument 都拆成 topic 可以改变粒度，却会增加分区和元数据成本。[K1][K2]

### 12.7 为什么 pull 不等于固定周期等待

Fetch 可在 broker 端等待足够数据或最大等待期限。满足返回条件时可以更早返回，`fetch.max.wait.ms` 不是每条消息固定加上的延迟。应用的 poll 周期、客户端预取、broker 调度、batch 和复制共同决定观察延迟。

同样，减小 linger 只减少一种主动等待，无法消除 producer queue、broker queue、复制、GC 和 consumer processing。长尾结论需要端到端测量；“Kafka 一定几毫秒”或“调参数就能稳定几微秒”都缺少适用条件。[K3][K4]

### 12.8 与 HFT 主链路连接的 journal-backed bridge

Bridge 从已提交 business journal 读取，把稳定 event ID、business seq 和 schema 写入 Kafka；delivery callback 成功后才保存相应输出进度。Crash 落在 Kafka 接受与 bridge cursor 保存之间时会重复，因此下游仍需业务 dedup。

如果 Kafka 是独立系统的审计或 trade capture 依赖，必须规定 bridge 最大 lag、journal retention 与不可用时是否继续交易。异步 bridge 可以隔离正常路径，但不能无条件同时承诺“完全不影响交易”和“无限停机也不丢审计”。

### 12 · 面试、笔试与 OA

Kafka partition log Kafka 的性能来自顺序追加、批量请求、page cache 等设计。单 partition 有序不等于全topic 有序。消费者 commit offset 是恢复位置，不能代替业务状态提交。

#### Q1　为什么提高 partition 数可能破坏同 key 顺序假设？

参考回答　常见 hash partitioner 的映射依赖 partition 数，扩容后同 key 可能迁移。旧分区未消费的消息和新分区消息没有统一顺序，需要迁移 barrier 或显式路由。

#### Q2　max.poll.records 是不是网络 fetch 的上限？

参考回答　不是。它限制 poll 交付给应用的记录数量。网络 fetch 和预取受其他 fetch 参数控制。不能仅调这一项来限制 broker 读量。

笔试 / Worked example

#### 每秒 100k 条 key 均匀分散到 10 partitions，每批 100 条。单 partition 填满 batch 的近似时间？

每 partition 10k/s，首条到第100条约 99/10000=9.9ms；linger 或已有 backlog 可能改变等待。

OA / Implementation exercise

#### 实现 partition completion tracker，worker 可乱序完成 offset，但 commit 不越过未完成记录。

用有序已交付记录队列 + completion 标记；按 delivered 顺序移除已完成前缀，提交最后一条 offset+1。不要假设 Kafka 可见 offset 无空洞。空间 O(in-flight)，总推进 O(N)。


## 13 | Kafka Replication & Exactly-once

设计问题：ISR、ACK、transaction 分别保护什么，为什么仍然不能保证外部交易 exactly-once？

### 13.1 Leader/Follower、ISR、HW、LSO

Follower 从 leader fetch 并追加，后续 fetch position 反馈复制进度；ISR 是符合同步条件的replica 集合，不是固定多数派。LEO 是 log end（exclusive）；HW 是安全可见边界，read_uncommitted 也不能任意读到 leader未复制尾部。

LSO 在存在未稳定事务时可能低于 HW；read_committed 跳过 aborted transaction 并受 LSO限制，未结束事务会延迟后续记录可见。

| Policy | 含义 |
| --- | --- |
| acks=0 | 不等待 broker ACK |
| acks=1 | leader 本地 append 确认，非完整复制 |
| acks=all | 等待当前 ISR 满足复制条件及 min ISR |
| min.insync.replicas | acks=all 的最低 ISR 条件，不是目标多数派 |

例如 RF=3，ISR 三个，leader LEO110/B108/C106，稳定简化模型 HW106；C 离开 ISR 后，B 到110 且 minISR=2，则可能推进至110。RF=5/minISR=2 并非多数派保证。ACK 不自动等于fsync。副本不足可能在 append 前或后报错，后者有unknown outcome。

### 13.2 Election 与 log repair

Leader epoch 帮助识别历史分歧并截断未提交冲突尾部。Unclean leader election 可能带来已确认数据损失；新版本的 eligible leader replica 机制及故障模型需核对版本。KRaft metadata 是共识日志，普通 partition ISR replication 并不等同每条记录运行 Raft。

跨站点 MirrorMaker 复制/offset 映射通常异步，不等于 RPO0 或原子跨集群切换。

### 13.3 Idempotent producer / transaction

Producer ID、epoch、per-partition sequence 识别协议重试的同一 batch；不是 payload hash，也不自动识别应用重新调用 send 或新 producer 的业务重复。Idempotence 的 acks/retries/in-flight 参数约束需按 client 版本检查。

Transactional ID 用于 fencing 同一逻辑 producer 的旧实例。

```
begin transaction
  consume input offset 100
  produce RiskUpdate + PositionUpdate
  sendOffsetsToTransaction(next offset 101, group metadata)
commit transaction
```

Coordinator 通过事务状态和各分区 marker 完成 commit/abort。read_committed 消费者只观察符合条件的事务结果；commit 使 Kafka 输出与输入 offset 具有同一事务边界，并不创造跨分区全局实时 snapshot。若abort，重新消费输入，恢复本地 speculative state（例如changelog）。

### 13.4 外部副作用

Exchange 不是 Kafka transaction participant；发送订单后、commit 前崩溃仍可导致重复发送；先 commit 再send 可能遗漏。需要 durable order intent/outbox、稳定 order ID、venue session recovery、fencing、reconciliation。

DB 侧用 transaction + unique event ID 原子处理。问：acks=all 与 Raft quorum 相同吗？ 不同；ISR 动态成员和复制确认不能代替 Raft 的 term、vote 与 commit rule。


### 13.5 ISR 与 Raft quorum：相同副本数也不是相同协议

设 RF=3、acks=all、minISR=2，A/B/C 都在 ISR。新记录在 A/B，C 落后，写请求需要等待满足当前 ISR 复制条件；当 C 按协议退出 ISR，A/B 满足条件后可以完成。若 ISR 只剩 A，minISR=2 的写入不能正常成功。minISR 是最低同步集合约束，不能理解为“任取两个 ACK 就立即提交”。[K2][K3]

固定三 voter 的经典 Raft 需要两个成员，但还要求 term、投票资格、log matching 和当前 term commit rule。Kafka KRaft metadata quorum 与 partition 的复制确认也应分开解释。两种系统都不能仅凭节点数量宣称相同断电保证。

### 13.6 ACK 成功与存储故障假设

Kafka 多副本通常依赖不同节点和操作系统缓存配合存储持久化；acks=all 本身不等于每个 record 在每个 ISR 都执行 fsync。若故障模型包括所有机器同时断电，需要核对 flush、存储掉电保护、同步语义和恢复实验。独立主机崩溃与机房共电源故障不能混为一谈。[K1][K5]

同理，Unclean election、可选的版本特性及恢复策略会改变损失与可用性边界。本文用固定版本的传统 ISR 模型解释原理；生产参数必须记录 server/client 版本，不能从“Kafka”三个字推导完整保证。

### 13.7 Exactly-once 的边界反例

消费 offset100，向交易所发单成功，进程在 Kafka transaction commit 前崩溃：输入可能再次消费，交易所订单却已存在。反过来先提交 offset、再发单，则中间崩溃可能漏单。Kafka transaction 无法把不参与其协议的 exchange 纳入原子边界。

建议保留 durable intent，使用稳定 venue order identity、session recovery 和 fencing，发送结果回到权威状态。若写入外部 DB，可在该 DB 的同一 transaction 中执行 unique event ID 检查与业务更新。这里的业务幂等与 Kafka producer 的 batch-level idempotence 是不同机制。[K1][K6]

### 13 · 面试、笔试与 OA

Kafka ISR、事务与外部副作用acks=all 是当前 ISR 的确认语义，与 Raft 固定多数派不同；min.insync.replicas 是写入可用性的约束。Kafka transactions 保护 Kafka 内部读-处理-写边界，不是跨所有系统的事务。

#### Q1　RF=3、min ISR=2、acks=all，ISR 从3缩为2或1时会怎样？

参考回答　ISR=2 时可在符合其他条件下接受写入并等待当前 ISR；ISR=1 时不满足 min ISR，写入会失败或被拒绝。具体错误时点依写入阶段而异。

#### Q2　read_committed 为什么可能被长事务阻塞？

参考回答　读取只能越过稳定边界，最早未完成事务限制 LSO。未提交或已中止记录不会作为已提交数据交付；后面的可用记录也可能被暂时挡住。

笔试 / Worked example

#### 某 partition 的 LEO=130（exclusive），HW=120，最早未完成事务起点为115。忽略其他细节，read_committed 能看到哪个边界？

LSO=min(HW,115)=115；只能交付 offset<115 的可见非中止数据。LEO 与 HW 之间不可作为已复制可读数据。

OA / Implementation exercise

#### 设计 Kafka-to-Kafka consume/transform/produce worker 的事务重试状态机。

事务中写输出及 input offsets；abort 后重新处理，fatal fencing 后停止。外部副作用不放进 Kafka transaction 的保证内。测试 rebalance、commit timeout、abort 和 duplicate business ID。


## 14 | Solace Direct / Guaranteed / HA

设计问题：如何选择面向低延迟 topic routing 的 Direct 和面向可靠交付的 Guaranteed messaging？

### 14.1 Broker / topic routing

Solace PubSub+ 提供 topic-based routing、subscriptions、queues/topic endpoints、broker与 client session。Topic hierarchy 与 wildcard routing 允许发布端和消费者解耦；Queue 可绑定匹配的 topic subscription，实现可靠消费。

Broker 部署带来集中路由、安全、管理及 HA，同时也引入 shared resource、queue、网络 hop与 tail。

| 模式 | Direct | Guaranteed (persistent/non-persistent 按配置) |
| --- | --- | --- |
| 正常路径 | 低开销即时分发 | broker spool / delivery state |
| 慢或断开消费者 | 可能丢失 | durable endpoint 可保留，受配置容量限制 |
| ACK | 不是持久业务确认 | publisher/consumer ACK 分离 |
| History | 通常无历史保证 | queue/redelivery；replay 是另有配置的能力 |

### 14.2 Direct vs guaranteed failure semantics

Direct 适合 full quote、可恢复行情快照或 best-effort monitor；不能依赖它恢复丢失的incremental ticks。Guaranteed delivery 受 endpoint durability、spool 容量、TTL、quota、redelivery、ACK 和 HA 配置约束。

Publisher ACK 与 consumer ACK 保护不同边界；应用收到消息后若先 ACK 后 commit，可能丢业务；先commit 后 ACK，可能 redelivery，需 idempotency。Topic eliding（适用配置）不等于每个业务 key 的完整状态恢复。

### 14.3 HA、DR 与 replay

Broker HA 的 active/standby 同步/仲裁机制负责 broker 可用性和相应消息状态；跨站点replication 另有 RPO/RTO 及切换协议。Reconnect 恢复 client session 或 flow，不自动恢复应用 state。Message Replay 功能依配置的 replay log 和历史范围，不能与普通 queue ACK、redelivery 混淆；不同版本/服务层级限制需核对。

案例：collector 平时接收 delta；出现 gap 后 snapshot 能恢复当前状态，但不能补回缺失的历史ticks。若 audit要求完整 tick history，应在可靠源/权威 ingress 录制，并用 seq 定位丢失范围；broker 无法恢复上游从未收到的数据。

### 14.4 Kafka / Aeron comparison

Solace 强调 topic routing 和 broker 消息交付；Kafka 强调 partition log、independent offset与 retention；Aeron 强调低延迟直接 stream 与 position，Archive 独立录制。选择 Direct/Guaranteed 取决于业务可丢失性，不是简单的快/慢标签。

测试 slow subscriber、spool full、ACK lost、broker failover、replay、客户端重复处理。 问：Guaranteed 是否 exactly-once trade processing？ 不自动保证。业务 state 与 dedup 必须原子提交，外部执行需 reconciliation。


### 14.5 Solace 已提供什么，自研 runtime 还需要什么

Solace 已有 Pub/Sub、topic routing、Direct/Guaranteed 交付，以及 request/reply 模式和相应 API。团队自己实现了 typed RPC、业务订阅、封装、超时和重试，并不能推导产品不存在这些基础能力。更准确的分层是：broker/API 提供消息机制，业务 runtime 定义服务语义与恢复合约。[S1][S2]

| 层次 | 产品/API 可提供 | 应用仍需定义 |
| --- | --- | --- |
| 路由 | topic、wildcard、endpoint、ACL | 服务命名、数据范围、schema |
| 请求回复 | ReplyTo、CorrelationID、相关 API | typed method、稳定业务 ID、未知结果 |
| 可靠投递 | spool、ACK、redelivery、HA 配置 | 原子业务 apply、dedup、恢复期限 |
| 业务订阅 | 消息兴趣的安装与传播 | snapshot cut、LIVE、unsubscribe fence |
| 服务发现 | 可与管理/控制组件集成 | owner、incarnation、readiness、路由版本 |

Request/reply over messaging 不等于完整 gRPC 语义；反过来 gRPC 的调用与解析机制也不等于企业 topic mesh。封装可以统一接口，但不能隐藏不同 transport 的可靠性边界。

### 14.6 两个 ACK 与至少一次处理

Publisher 等到 broker ACK，说明 broker 侧满足相应接收条件；consumer 是否完成业务是另一件事。Consumer 如果先 ACK 再写 DB，crash 后消息可能不再重投而业务没完成；先 DB commit 再 ACK，crash 后会重投，因此需要 DB transaction + unique event identity。

Guaranteed 的历史保留还受 endpoint durability、spool、TTL 和 quota 约束。专门配置的 Message Replay 与普通 redelivery 不同。Direct 快照分发可以容忍部分丢失，但依旧需要 epoch、version、freshness 和缺口恢复。[S3][S4]

### 14.7 Broker HA、应用 HA 与跨地域复制

Broker failover 保护 broker 服务及相应消息状态；应用 owner、风险占用、FIX session 和外部执行权仍由应用设计。跨站点 replication 的同步策略、RPO/RTO 和切换前沿应单独配置验证。不能把 active/standby 两个 broker 的图当成端到端零丢失证明。

多地域 selective fan-out 的价值是只把有订阅兴趣的数据引入目标地域，但实际节省取决于订阅传播、拓扑和消息分布。动态路由减少应用连接管理，同时引入 broker shared resources 和网络 hop。需要测 fan-out、慢订阅者和 route churn 时的尾延迟。[S5]

### 14 · 面试、笔试与 OA

Solace topic routing 与可靠交付Direct 与 Guaranteed 不是同一种 ACK contract。Direct 适合可恢复的状态分发；Guaranteed 仍需要消费者在业务状态可恢复后 ACK。Broker HA 与应用 HA 分开。

#### Q1　Guaranteed publisher ACK 证明 consumer 已处理吗？

参考回答　不证明。publisher ACK 对应 broker 接受与配置条件；consumer ACK 是独立协议。消费应用应在业务效果和去重状态可恢复后 ACK。

#### Q2　为什么 eliding 不能用于 Trade Fill？

参考回答　eliding/最新值覆盖会跳过中间消息。Fill 是增量业务事实，省略可能改变 Position。仅当消息是完整状态且 key、版本、新鲜度明确时才可考虑覆盖。

笔试 / Worked example

#### 下游消费停顿，输入 20k/s、消息 256B、可用 spool=1GB。理想容量耗尽时间？

1e9/(20000×256)=195.3s。实际 spool metadata、复制、已有消息和 quota 会降低可用容量。

OA / Implementation exercise

#### 实现 per-key latest-value distributor，只有完整报价允许覆盖。

每 key 保存最后版本及 pending 标记；消费者按版本过滤旧报价。O(K) 状态，更新平均O(1)。测试同 key 连续更新、不同 key、公平性、snapshot 初始切点及失效标记。


## 15 | NATS / RabbitMQ / Redis Streams

设计问题：在轻量服务通信、工作队列、可保留消息流之间选择适合的工具。

### 15.1 NATS Core / JetStream

Core NATS subject-based Pub/Sub、request/reply、queue groups，低开销，但普通 Core 交付是 best-effort/at-most-once；离线 consumer 不自动获得历史。JetStream 将 stream 持久化，配置 file/memory storage、replicas、retention、durable consumer、push/pull、ACK/redelivery。

JetStream 可用 Raft 保护相应replicated stream/consumer state；dedup window 和 double ACK 等保证有明确范围，仍非外部业务 exactly-once。Subject hierarchy 适合 control/event distribution；需要管理 max age/bytes、slow consumer、backpressure。

### 15.2 RabbitMQ

Exchange（direct/topic/fanout/headers）将消息路由到 queue；binding 定义路由。Work queue 消费可由多个 worker 分摊，prefetch 限制未 ACK 数量。Publisher confirm 说明 broker侧接受/复制条件，consumer ACK表示消费方确认；持久消息、持久 queue、quorum queue 的配置及故障模型必须匹配。

Quorum queue 使用Raft；普通 classic queue 与 stream 特性不同。Redelivery 可能重复；requeue、DLQ、poison message 需明确策略。AMQP queue 不天然提供长历史任意 offset replay，RabbitMQ Streams 则是另一种日志模型。

### 15.3 Redis Streams

XADD append，stream ID 通常由时间部分和 sequence 组成；XREAD 可按 ID 读取，XREADGROUP 支持组消费；PEL 记录 pending delivery，XACK 移除 pending，XAUTOCLAIM 可接管闲置消息（版本需支持）。XTRIM/MAXLEN/TTL 等保留策略可能影响恢复范围，不能假设ACK 等于永久保留。

AOF/RDB、异步 replication、failover 配置决定实际 durability；Redis 不应无条件用作零丢失权威交易日志。

| 特性 | NATS Core /JetStream | RabbitMQ | Redis Streams |
| --- | --- | --- | --- |
| 主要抽象 | subject / stream | exchange / queue | key / stream |
| 可恢复历史 | JetStream | Streams 或特定配置 | retained entries |
| 消费状态 | consumer ACK | delivery ACK | group PEL |
| HFT 候选 | control / async distribution | task / enterprise | cache-adjacent async events |

### 15.4 选型与故障验证

优先使用现有成熟组件，避免为相同需求引入三套 broker。对关键 trade capture，需权威 log、稳定业务 ID、可靠 replay 与明确 retention；monitoring/control 可以采用轻量机制。测试broker loss、consumer crash、ACK loss、poison message、retention expiration、lag/PEL growth、重启后是否重投。

问：消息已从 queue ACK是否能重新读历史？ 不一定；queue 消费与日志保留是不同模型，必须依据产品的独立 replay/stream 功能。


### 15.5 从“消息还在不在”区分三种消费恢复

NATS Core 离线接收者没有天然历史；JetStream durable consumer 在保留和 ACK 配置范围内可恢复。RabbitMQ 工作队列 ACK 后通常释放待处理消息，RabbitMQ Streams 是另外的日志模型。Redis Streams 的 PEL 表示组的 pending delivery；XACK 清除 PEL 引用并不自动删除 stream entry。[N1][N2][R1][R2]

恢复步骤应回答：消息本体仍在吗、旧 consumer 是否还持有执行权、重投会不会重复业务效果。XAUTOCLAIM 或 broker redelivery 接管待处理记录，并不能停止旧 worker 在暂停后继续写 DB。

### 15.6 同一条成交链路如何比较

比较候选系统时统一要求：broker 接受后的主机故障保护、consumer crash 重投、幂等 apply、最大离线期限和恢复速度。Core NATS、RabbitMQ quorum queue、Redis 异步 replication 不是等价 durability 配置。

Redis WAIT 增加副本确认并不自动把整个 Redis 部署变为线性一致的权威事务日志。涉及零丢失的承诺必须核对完整持久化和 failover 协议。选择建议置信度中：它依赖团队已有运维能力及故障预算，不能仅按功能矩阵决定。[R3]

### 15 · 面试、笔试与 OA

NATS、RabbitMQ、Redis Streams三者各自保护的对象不同：NATS stream/consumer、RabbitMQ queue/stream、Redis 数据结构与复制。不能把所有 ACK、queue group、consumer group 视为相同协议。

#### Q1　Redis Streams XACK 会删除 record 吗？

参考回答　不会；XACK 移除消费组对应 PEL 中的 pending 记录，stream retention 独立管理。XCLAIM/XAUTOCLAIM 不是旧消费者的 fencing。

#### Q2　NATS JetStream dedup window 和 RabbitMQ publisher confirm 能保证外部业务 exactly-once 吗？

参考回答　不能。前者通常保护有限窗口中的消息 ID 重复，后者确认 broker 层消息接受。业务状态必须有自身去重和提交边界。

笔试 / Worked example

#### 任务服务时间 1ms，单 worker 串行，prefetch=100。最大处理容量？如果收到满prefetch 且无其他队列，最后任务等待约多久？

容量约 1000/s；最后任务等待约 99ms（不含服务本身）。prefetch 有助吞吐，但会增加worker 本地积压。

OA / Implementation exercise

#### 设计 lease-based task consumer，支持 timeout 后重新分配。

taskId 稳定；authority 发递增 attempt token；最终 commit 校验 token 且 dedup。旧worker 可能仍运行，不能仅凭 timeout 认为停止。测试两 worker 并发完成、ACK lost、重启。


## 16 | SBE Internals & Schema Evolution

设计问题：为什么固定布局的二进制 schema 对微秒级交易协议有价值？如何保证版本兼容？

### 16.1 Wire layout

Simple Binary Encoding 将业务 schema 定义为 XML，generator 输出 C++/Java 等 codec。典型 message header 含 blockLength、templateId、schemaId、version（具体 schema 可定义不同 layout）。

固定 block 通过已知 offset 读取，repeating group 使用 dimension header 与 entry block length，variable data 使用 length prefix。

常见 layout 是 fixed block → groups → variable fields；按 schema 定义的 byte order 和字段类型解析，不应将 wire bytes 直接 reinterpret_cast 为任意 C++ struct。

```
[Message Header][Fixed Block][Group Dimension][Entry ...][Var Data]
  templateId    price/qty     count/blockLen
  blockLength   flags/enum
  schemaVersion
```

### 16.2 Flyweight / direct encoding

```
// Illustrative generated codec API (schema-specific).
MessageHeader hdr;
OrderEncoder order;
hdr.wrap(buffer, offset, capacity);
order.wrapForEncode(buffer, offset + headerLen, capacity);
order.price(priceTicks).quantity(qty);
// Encode repeating groups and variable fields in schema order.
```

Flyweight 按需读取字段，无需构造完整 object graph；可直接 encode 到 Aeron tryClaim 区域（长度受单frame 限制）。需要检查 buffer bounds、整数溢出、nullValue、decimal exponent/mantissa、enum unknown、repeating-group count 与生命周期。

固定点 price 避免不必要的文本转换；精度必须按 venue 定义。

### 16.3 Schema evolution

Decoder 使用 actingVersion / actingBlockLength；新字段应按规则追加、保留原 offset 和语义；旧 decoder 通过 blockLength 跳过未知 fixed tail，新 decoder 对老版本字段使用规定 null/default。不能改变旧字段含义、类型、offset、template ID，也不能随意重排 variable/group。

具体 group 扩展兼容性需遵守 SBE 标准及generator 的版本能力，不能仅凭添加字段就断言可兼容。

| 变更 | 注意 |
| --- | --- |
| append fixed field | sinceVersion 与 acting block length |
| new template | 独立 templateId；旧端处理 unknown |
| enum extension | unknown handling，勿误映射 |
| change price scale | 语义变化，需新字段/template |
| group/var-data evolution | 按 schema 兼容规则验证 |

### 16.4 HFT validation

SBE 只定义 encoding，不负责 session seq、replay、durability 或 consensus。用 golden binary vectors、跨语言 codec、old↔new schema、截断/非法长度 fuzz、MTU 边界测试。测decode-only 与 decode+business lookup、encode+publish，区分 cache hot/cold 与消息大小。问：SBE 真正优势？ schema-defined offset、低allocation、低分支解析，而非无条件零拷贝或最快。


### 16.5 bounds checking 和 flyweight 生命周期

解析入口先验证外层 framing、message header 和最大长度，再读取 template/schema/version。对 group 验证 count、entry blockLength、剩余字节及嵌套边界；长度计算先除后比或使用 checked arithmetic，避免 count×entrySize 溢出。网络数据校验不应依赖 debug-only assert。

生成 codec 的边界检查开关、unknown enum 策略和 actingVersion 行为需固定到构建配置。越过异步队列传递 codec view 时，必须拥有原 buffer 的寿命。将 flyweight 存进 vector 并不复制被引用的数据。[E1]

### 16.6 Wire compatibility 不是业务兼容

旧 reader 可以跳过新增字段，不代表其业务决策仍正确。若新增字段是 `reduceOnly`、交易有效期或风险用途，旧服务忽略它可能违反业务约束。可采用新 template、capability negotiation 或启动 readiness 校验拒绝不支持的请求。

测试矩阵需覆盖 old writer/new reader、new writer/old reader、缺省/null、未知 enum、超长 group 和截断。在权威日志保存 schema identity，恢复程序必须能识别旧记录；codec 升级不能悄悄改变历史价格尺度。

### 16 · 面试、笔试与 OA

SBE 布局与兼容SBE fixed block 优势来自 schema 预定偏移和简单读取；group/var-data 仍是顺序游标。blockLength 不等于 message 总长度。旧新 codec 兼容必须同时保护 wire layout 和业务意义。

#### Q1　为什么不能直接 reinterpret_cast 网络 payload 为 C++ struct？

参考回答　可能违反 alignment、object lifetime、aliasing；还存在 padding、endianness 和越界问题。使用生成 codec 或 memcpy 到对应标量，再处理字节序。

#### Q2　新增 fixed field 如何兼容旧版本？

参考回答　在规则允许位置追加，不改变旧字段 offset/语义；decoder 使用 actingVersion 与actingBlockLength。新增字段在旧版本缺失时的业务默认需要定义。

笔试 / Worked example

#### header=8B，root=24B，group dimension=4B，3个固定 16B entry，无其他数据。总长度？blockLength？

总长 8+24+4+48=84B；root blockLength=24B。group entry blockLength=16B，不应把两者混用。

OA / Implementation exercise

#### 实现 length-prefixed SBE-like decoder，先验证 packet 和 message bounds，再dispatch templateId。

附录 C 提供简化边界解析器。避免 unaligned typed loads，验证长度≥header、长度≤remaining；未知模板按外部 framing 跳过。O(bytes) 扫描；测试截断、0长度、未知类型、整数溢出。


## 17 | Protobuf / FlatBuffers / Cap'n Proto

设计问题：编码成本、随机访问、schema evolution 与可维护性之间如何取舍？

### 17.1 Protocol Buffers

Protobuf 采用 field number + wire type，varint（小正整数更紧凑）、ZigZag（signed 类型）、fixed32/fixed64、length-delimited 等 wire encoding。未知字段通常可跳过；重复字段、嵌套消息和 packed encoding具有灵活性。

它常需要 parse/build object 或 arena；生成代码可优化分配，但不能假定随机访问等同固定offset。保留已删除 field number，勿重用；新字段需考虑 presence/default、枚举及语义兼容。

```
message OrderIntent {
  uint64 request_id = 1;
  sint64 price_ticks = 2;
  uint64 quantity = 3;
  reserved 4;
  uint32 schema_context = 5;
}
```

Protobuf 更适合 control API、RPC、配置及跨语言服务；对极热交易路径评估 parse/copy/arena 的 p99.9。

### 17.2 FlatBuffers

FlatBuffers table 通过 vtable 和 offset 查找字段，struct 固定布局，vector/string 按 offset 寻址。可以直接访问serialized buffer，避免构造完整对象；构建端通常逆向构建及维护 offset，读取端可能增加间接访问和 cache miss。

用 verifier 校验不可信 buffer；buffer 生命周期须覆盖全部 view。Table 追加新字段应遵守 ID/default 规则，不能任意更改 struct layout。适合较复杂的读多写少状态、跨语言 snapshot/control message。

### 17.3 Cap'n Proto

Cap'n Proto 以 word（通常 64 bit）、segment、pointer 和 struct/list 布局为核心，强调直接在编码表示上访问数据；packed encoding 是独立压缩表示，解包后才有直接访问优势。跨segment、far pointer、traversal limits、输入校验及生命周期都影响真实成本。

Schema 演进依赖稳定 ordinal 和类型规则。

| Dimension | SBE | Protobuf | FlatBuffers | Cap'n Proto |
| --- | --- | --- | --- | --- |
| Fixed field access | 直接 offset | 通常 parse | vtable/offset | word/pointer |
| 编码密度 | 固定宽度，可能padding | varint/tag 灵活 | offset/vtable overhead | word alignment/packed |
| 典型场景 | hot trading | RPC/control | read-heavy schema | direct access /RPC |
| 复杂数据结构 | groups/var data | 丰富 | table/vector | struct/list |

### 17.4 Benchmark 与选型

测真实 schema（小型 quote、order、带 group 的 book、较大 snapshot），encode/decode、字段访问、allocation、LLC/TLB、实际 wire bytes 和 p99.9；不要只比较一次 parse的均值。Native C++ struct 适合同进程、同 ABI 的短生命周期事件；跨进程/网络/历史存储应使用稳定格式。

问：zero-copy decoding 是否保证更快？ 不保证；offset chasing、验证、cache locality 和build cost 都可能占主导。


### 17.5 按访问模式比较，而非只测 parse 一个对象

若 quote 只有固定的 price/qty/version，SBE 的固定偏移通常易于形成简单路径。若管理接口有大量可选字段，Protobuf 的 IDL 和生态可能减少维护成本。大 snapshot 需要随机访问少数字段时，FlatBuffers/Cap'n Proto 的直接访问值得评估，但 offset chasing 和 verifier 也要计入。

完整实验应分 encode、validate、selective read、full traversal、copy-to-state 和 buffer lifetime。不能把“未访问的字段不解析”与“解析全部字段”的两组不等价工作比较。[E2][E3][E4]

### 17.6 可演进历史记录的三个版本

Wire schema version 描述布局；business semantics version 描述解释规则；snapshot/state version 描述恢复状态结构。三者可能独立演进。修改 qty 的单位即使 wire type 仍是 int64，也已改变业务语义。

迁移应保留原始 schema 和明确 conversion，使用 golden records 验证重放后状态。稳定 hash 应按规范字段顺序和精度生成，不 hash raw C++ object bytes，也不要把可能变化的序列化输出默认当 canonical representation。

### 17 · 面试、笔试与 OA

Protobuf、FlatBuffers、Cap’n Proto Protobuf 以 tag/wire type 表达字段，适合变长编码和生态互操作。FlatBuffers 通过 vtable和 offset 按需读取；Cap’n Proto 采用 word/pointer/segment 布局。真正性能取决于访问模式、编码长度、验证和 cache。

#### Q1　Protobuf Arena 能否做到完全 zero-copy？

参考回答　Arena 主要减少对象分配与释放成本，通常仍要解析 wire 数据并构建对象。不能仅凭 arena 就假定不复制字符串或不分配内存。

#### Q2　FlatBuffers 为什么仍需 verifier？

参考回答　直接通过 offset 访问并不保证输入合法。来自不可信或损坏数据源的 buffer 必须检查边界、offset、嵌套等；验证成本应纳入 benchmark。

笔试 / Worked example

#### 字段1 uint64=150，字段2 uint32=42，字段3 sint64=1000，字段4 uint32=10，计算protobuf bytes。

key 分别 08、10、18、20；150→96 01，42→2A，ZigZag(1000)=2000→D0 0F，10→0A。合计 08 96 01 10 2A 18 D0 0F 20 0A（10B，不含外层 framing）。

OA / Implementation exercise

#### 实现安全 uint64 varint decoder，返回 value 和 bytes consumed。

最多10 bytes；第10 byte payload 只能为0或1，必须终止；截断或 overflow 返回错误。O(min(10,n))；测试 0、127、128、2^64-1、11-byte 非法输入。


## 18 | FIX / FIXP / ITCH / OUCH / CME MDP 3.0

设计问题：区分 encoding、session、market data、order entry 与业务恢复。

### 18.1 Protocol stack

| 协议 | 职责 | 顺序 / 恢复 |
| --- | --- | --- |
| FIX tag-value | session + trading messages | MsgSeqNum、ResendRequest、Gap Fill |
| FIXP | performance session | directional flow semantics |
| SBE | binary encoding | 不负责排序/recovery |
| ITCH | market data events | 外层 transport/session |
| OUCH | order entry | venue request identity +session |
| MoldUDP64 | UDP framing | first message seq + count |
| SoupBinTCP | TCP framing/session | sequenced server data、resume |
| CME MDP3 | market data | packet seq、A/B、replay、snapshot |
| CME iLink3 | FIXP/SBE order entry | UUID、retransmit、NotApplied |

FAST 使用 template/operator/dictionary state；缺失消息还可能破坏 decode state，而 SBE 普通字段不依赖历史 dictionary。具体venue spec 是权威，协议层次不完全对应同一 wire stack。

### 18.2 FIX session and order lifecycle

FIX 逻辑 session 可跨 TCP 连接，维护 nextSenderSeqNum/nextTargetSeqNum；Logon(A)、Heartbeat(0)、TestRequest(1)、ResendRequest(2)、Reject(3)、SequenceReset(4)、Logout(5)。

收到 104 而期待 101，缓存新消息、请求 101-103。原 heartbeat/test 可按规则 gap fill：35=4,34=101,123=Y,36=103；重传 execution 103保持原 34=103，43=Y，122=origSendingTime。PossDup 表示可能重复，不能直接丢弃；PossResend 可表示不同session seq 的业务重发。

Reset mode 不应绕过 OMS 恢复。

| FIX tag | Meaning | FIX tag | Meaning |
| --- | --- | --- | --- |
| 11 | ClOrdID | 41 | OrigClOrdID |
| 37 | OrderID | 17 | ExecID |
| 39 | OrdStatus | 150 | ExecType |
| 14 | CumQty | 151 | LeavesQty |
| 32 | LastQty | 31 | LastPx |

New(D)、Cancel(F)、Replace(G)、ExecutionReport(8)、CancelReject(9)、Status(H)。Pending Cancel 不等于canceled，仍可能有 fill；维护venue status 与 pending request 两套状态。正常working order 常有OrderQty=CumQty+LeavesQty，但 terminal/replace/correction要按协议。

TCP recv 处理半包/粘包；BodyLength(9) 为其字段后到checksum 前字节数，CheckSum(10) 为前面字节和mod256。低延迟 parser 可用string_view/from_chars/fixed-point、预分配、single pass；重复 group 不能用map<tag,value> 压平。

### 18.3 FIXP / iLink3

FIXP 将单向 application flow 区分 recoverable、idempotent、unsequenced、none；session control 与业务序列分离。iLink3 使用 Negotiate/Establish、UUID 与 NextSeqNo 等；同一UUID 的 reconnect 延续其序列域。

Exchange→client 的业务结果需要 retransmit，可能与 live 交错；client→exchange NotApplied 指明未应用请求，不能无条件重发已经过时的订单。根据 venue 规则推进序列并处理unknown outcome。

### 18.4 CME iLink 3：非对称 Flow

CME iLink 3 使用 FIXP 管理双向 Session，但两个方向的业务消息具有不同的可靠性语义。客户端发送的是具有时效性的交易请求；交易所返回的是需要恢复的业务结果。

| 方向 | Flow | 业务语义 |
| --- | --- | --- |
| Gateway 到 CME | Idempotent | 有时效的请求；缺口按 NotApplied 规则处理 |
| CME 到 Gateway | Recoverable | 恢复交易结果；应用需正确顺序和去重 |

### 为什么采用非对称设计？

Order Request 表达交易意图，具有时间敏感性。假设发送买单后连接断开，几秒后恢复时市场价格可能已经改变。自动重发旧订单可能不再符合 Strategy 的交易意图。

Execution Report 则表达已发生的业务事实：是否接受、成交数量、成交价格、是否撤销等。遗漏这些结果可能导致 OMS、Position 与 Risk Reservation 不一致。因此需要恢复遗漏的交易所消息，而不是用最新消息简单覆盖历史。

注意：At-most-once 不表示请求一定到达；Recoverable 也不表示网络永远不会重复传输。应用必须按 Session / UUID 与 Sequence 恢复有序交付，并按业务身份去重。协议层 Exactly-once 不自动保证 OMS 状态与 Dedup State 的原子提交，也不保证外部交易副作用恰好一次。

### 18.5 断线恢复：NotApplied vs Retransmit

方向 A：Gateway → CME（Idempotent）。若 CME 发现客户端序列缺口，会发送 NotApplied。客户端根据明确的未应用范围、订单有效性和当前会话规则，决定补发允许的请求或通过Sequence / NextSeqNo 跳过缺口。禁止无条件重发整个历史请求集合。

方向 B：CME → Gateway（Recoverable）。若客户端期待 101，却收到 104，则请求恢复 101-103，并暂存后续实时消息。Retransmission 与 Live 消息可能交错，只有连续前缀完成业务处理之后才推进 Applied Watermark。

例如：outbound 501 发出后断线，结果未知；inbound 期待101却收到104，恢复101-103，再按序应用101-104各一次。

不能因为 TCP 发送成功、请求超时或收到 NotApplied 就推断所有未确认订单均未执行。NotApplied 只证明其明确覆盖的协议范围；其余未知订单仍须通过 Execution Report、Drop Copy 及交易所支持的查询机制核对。Risk Reservation 在结果不明时保留必要保护。

### 面试 / 笔试 / OA

Q1：为什么双向都用 Recoverable 不一定合适？ 参考回答：请求的意图可能随时间失效，但已发生的成交事实必须恢复。分开处理两方向可避免强制自动重发过期请求，同时保留业务结果的可恢复性。

Q2：收到 104、101、103、102、104 时如何处理？假设初始 Applied=100，依次缓存缺口后的事件，101 到达后推进至 101，103 仍需等待 102；最后一次 104 为重复。最终 Applied=104，按序应用 101-104 各一次。

OA：实现固定容量 Reorder Window，区分 UUID、重复消息、缺口、越界与业务提交失败；同时维护独立 outbound pending request 表。断线时禁止把 Unknown Outcome 直接转换成Rejected。

CME 官方：Session Layer - Initialization and Binding CME 官方：Session Layer - Transferring CME AutoCert+：Real-Time Resend

### 18.6 Market data / ITCH / MoldUDP64

ITCH Add(A/F)、Executed(E/C)、Cancel(X)、Delete(D)、Replace(U)、Trade(P/Q)、Broken Trade(B) 等描述可见 book 及其他事件；不是所有 trade message 都直接减少可见 book。L3→L2 需orderId→(instrument,side,price,remainingQty) 查找，因部分事件不重复携带价格。

Flat hash + price-level array + bitmap/hierarchical bitmap 可优化 top N；寻找下一非空价位不天然 O(1)。 MoldUDP64 downstream header：10B session、8B first seq、2B count；每message block 有2B length。

普通 packet next = first +count；heartbeat/end-of-session 特殊 count 需单独处理。若expected105，packet first103,count5，应丢103/104、处理105-107，不能整包丢弃。

SoupBinTCP 通常 2B packet length + type + payload；sequenced server messages 用计数恢复，unsequenced 不增加序列。OUCH 5.0 的 UserRefNum/flow channel 遵守 venue scope 和递增要求，不可用无作用域全局 ID 替代。

### 18.7 CME MDP3：A/B、replay、snapshot

MDP3 使用 packet-level sequence，而 MoldUDP64 是 message-level。A/B 同时接收，first valid arrival +dedup，不等待两路。若两路均缺 seq102，缓存后续 packet，采用短 grace window 或立即 replay；依据arrival skew/延迟预算选择。

Reorder ring 用 seq & mask，完整 seq/generation 防 collision。恢复层级：A/B masking →incremental historical replay（服务范围内）→ market snapshot → reference data/init。

```
if (older(seq, expected)) return; // same validated epoch
if (seq == expected) {
    applyPacket(packet); ++expected; drainContiguous();
} else if (!reorder.tryInsert(packet)) {
    enterSnapshotRecovery();
} else { detectGap(); }
```

Snapshot 必须与 incremental 位置一致。CME 的 LastMsgSeqNumProcessed、SecurityID、RptSeq、TransactTime、TotNumReports、MatchEventIndicator 等字段需要按实际 MBP/MBOFD template 规则处理；不能因为 packet seq<=某个 instrument snapshot 就丢掉整包其他instrument 的增量。

Snapshot 恢复当前book，不必然恢复全部历史 trade ticks。

### 18.8 Gateway recovery

Session established ≠ business ready。Order send 后断连，可能尚未到达、accepted、partially/fully filled；不能盲目用新 ID 重发或释放 risk。

利用 session recovery、order status、drop copy、stable identity、fencing、reconciliation；drop copy 与 order entry 的 session seq 不可比较，共同 execution identity 必须按venue scope 定义。

Journal 保存 intent、reservation、outbound identity、inbound execution、dedup、ownership、checkpoint。按 instrument/partition 恢复依赖，不强制全局 barrier。 问：为什么TCP ACK 后还需 FIX recovery？

TCP 确认连接内字节，不确认跨连接 session 或业务执行结果。测试： A/B 单/双路 loss、partial overlap、snapshot merge、FIX reconnect、fill/cancel race、ACK lost、trading day reset、old gateway resume。

### 18.9 Market access 恢复案例：区分消息恢复与状态恢复

假设 channel 期待 packet 1201，而 A/B 均收到1203；1202 同时丢失。将1203暂存在 reorder buffer，业务状态仍只 valid through1200。短暂等待冗余路径或请求历史 replay；若1201、1202能够恢复，按 packet order 应用并 drain1203，发布恢复后的 book。

如果缺口已超 replay window，就进入 snapshot recovery，并保存后续增量。每个 instrument的 snapshot cut 可能不同，需要分别验证其增量覆盖与 event boundary。不可简单将所有instrument 一起跳到1203。

| Recovery stage | State published to downstream |
| --- | --- |
| Gap detected | Stale/invalid，保留最后已知 applied version |
| Replay in progress | Received watermark 可继续上升，applied 未必推进 |
| Snapshot loaded | 只证明指定 instrument/cut 的初始状态 |
| Incrementals merged | 已连续恢复到确定 position |
| Trading ready | 依赖的行情、OMS、risk、执行权均满足条件 |

对 Order Entry，恢复重点不同：若订单请求 seq201 已发送、未收到 ACK，NotApplied/retransmission、execution report、drop copy 或 status query 可提供证据；若仅得到最新open-order snapshot，无法保证已经完全成交的订单被发现。

恢复期间维持 reservation，直到权威业务结果明确。不能将行情的snapshot-conflation 直接套到订单状态机。


### 18.10 协议序号和业务身份的两张表

Session table 记录 UUID/session、方向、next sequence 和 replay 状态；Order table 记录稳定订单 ID、venue ID、累计成交、剩余量、pending cancel/replace 和未知结果。两者关联但不能互相替代。

同一 Fill 通过 order-entry 和 drop-copy 到达时，session sequence 不同。去重必须使用 venue 定义的执行身份或可靠映射。Trade correction/bust 是新业务事实，不应因引用旧 ExecID 就直接忽略。具体字段 scope 和恢复范围依交易所及双边 profile，不能用通用描述替代。[F1][F2]

### 18.11 一次 cancel race 的确定处理

订单 100 股已成交 30，发 Cancel 后又成交 20，最后收到撤单确认剩余 50。Pending Cancel 期间不能把 reservation 全部释放；需要应用新 Fill，把 cumQty 推到 50，再按最终结果释放合法剩余。若 cancel reject 到达，订单可能继续 working。

若消息重传、乱序或多通道重复，应先恢复其正确业务关系，再推进 applied progress。未知 Fill 或数量不一致不是可以静默忽略的日志噪声，应隔离受影响订单/风险域并触发核对。

### 18.12 端到端恢复验收

Feed Handler 验证 packet/session 连续只是第一层；book rebuild 后还要验证 instrument 状态、snapshot 切点和应用增量前沿。Gateway 的 session recovered 也不等于 OMS 已核对所有未知订单。外部市场事实可能已发生，内部本地 DB 暂无记录不能证明未执行。

验收样例应同时包含 session gap、A/B 双路缺包、partial packet overlap、snapshot 期间继续 live、duplicate Fill、late CancelReject 和 reconnect。具体 venue 行为以对应版本规格为准，本文例子是教学模型。

### 18 · 面试、笔试与 OA

FIX、ITCH、MDP 与交易恢复市场数据恢复保护连续 book 状态，订单恢复保护实际外部结果。MoldUDP64 的 message sequence 与 MDP3 的 packet sequence 不相同；每个 venue 的 session、epoch 和业务 ID scope 必须按规则定义。

#### Q1　L3 order book 如何高效维护 L2 top N？

参考回答　用 orderId→order 元数据查找原 side/price/remaining，更新 price-level aggregate；价格可离散且范围可控时用 array/bitmap，否则用有序结构。更新成本与 top N查找成本分别说明。

#### Q2　FIX PossDupFlag 能否作为唯一业务去重条件？

参考回答　不能。它是 session 重传提示；不同 session 的同一 Fill 可能具有不同序号。需要venue 定义的共同 execution/trade ID 或可靠映射，并区分 correction。

笔试 / Worked example

#### MoldUDP64 expected=105，收到 first=103,count=5 的普通 packet。应该 apply 哪些消息？

包包含103..107；解析并跳过103、104，apply105、106、107，expected=108。需先验证session 与 message block 长度；特殊 heartbeat/EOS count 不能套普通计算。

OA / Implementation exercise

#### 实现 L3→L2 order book：Add、Execute、Cancel、Delete，输出 top N bid/ask。

参考附录 C。使用 hash by orderId + ordered price map，更新 O(log P)（hash 平均O(1)）；top N O(min(N,P))；测试 partial fill、最后一个 order 删除、重复 ID、超额cancel。

#### OA 深入：用输入输出样例验证 Feed Handler

先给出事件序列：Add(1,bid,100,10)、Add(2,bid,100,20)、Execute(1,3)、Cancel(2,5)、Delete(1)。每步聚合量为10、30、27、22、15。重复 Add 同 ID 应报错；缺失 orderId 或超额Execute 不能随意忽略而继续发布“valid” book。讨论有序 map 的 O(log P) 更新与bounded price ladder 的 O(1) 常见更新；后者寻找下一非空价位仍受 bitmap 层级及价格分布影响。附录 C.4 是易验证 baseline。


## 19 | Sequencer & Global Ordering

设计问题：只串行化必须有共同顺序的业务事件，将排序与执行、提交分开。


[FIGURE:dependency]

### 19.1 Ordering domain 与 arbitration

Exposure700、Limit1000；Reserve200 后 Limit→800，产生 exposure900/limit breach；先调整 limit 再reserve 则 reject。非交换状态转换需要同一权威顺序。独立 EURUSD/USDJPY 状态不一定需要全序；共享 firm credit 则需要协调。

Atomic fetch_add 只分配 ID，不保证 publication order（101 stalled，102/103 published）或HA。

First observed、round robin、weighted/priority、timestamp/causal ordering 是不同策略；bounded poll 防starvation，不能破坏 session 顺序或交易所公平性。PTP 同步时钟不消除network delay/late events；event-time reorder 需 watermark 或最大迟到协议，等待窗口直接增加 latency。

Lamport: a→b ⇒ L(a)<L(b)，逆不成立；vector clock 可识别并发，O(N) metadata。业务dependency vector 不一定是真正 vector clock。

### 19.2 Pipeline version 与 selective fanout

D1 与 D3 在 Pipeline A，D2 在 Pipeline B 依赖 D1。全局业务 seq 不等于全局 barrier。若 direct input110、D1 delivered107、commit109，则 D2 ready=107；D3=103 不参与（假设独立）。但 D1 最新状态110 不等于可读到107，需 immutable result、versioned ring、ordered join 或MVCC。

processed/produced/delivered watermark 分开。

| Global seq | Routing | A destination seq | B destination seq |
| --- | --- | --- | --- |
| 101 | A | 1 | - |
| 102 | B | - | 1 |
| 103 | A+B | 2 | 2 |
| 104 | B | - | 3 |
| 105 | A | 3 | - |

Per-destination seq 检测transport gap；global seq 关联依赖；progress marker 表明已扫描并交付所有必要事件through V。Marker 必须与数据同一 FIFO 或通过显式barrier 证明顺序。LastChanged105 与ValidThrough110 可不同。

Derived result 继承 input version + stage/outputIndex，新的权威决策则需要自己的日志位置。

### 19.3 Commit、sharding、HA

Assigned/published/recorded/durable/replicated/committed/applied/checkpointed 是不同进度。计算可与commit 并行，但 speculative state 要回滚且不可越权输出。假设 seq1、commit8、compute6、output1µs，串行16µs、理想并行10µs；非实测。

3.5GHz/350cycles 理论10M/s，不含 queue/fanout/IO。按独立 account/instrument/book 分shard；共享额度不能靠各 shard local check 保证，用 central reservation、事务或escrow（额度总和不超过总 limit）。

Leadership term 变更时未提交尾部可被合法替换；恢复权威日志及commit、dedup，而不是只保存 nextSequence。Fencing 保护实际执行边界。确定性 replay 需记录配置、时间、外部输入、随机结果，固定业务归约规则；无需线程调度完全一致。

### 19.4 C++ pattern

```
while (work < budget) {
    if (!pending) pending = takeAndAssign(nextSeq);
    if (!pending) break;
    auto r = log.try_append(*pending);
    if (r == BackPressured) break;
    if (r != Accepted) { fault(); break; }
    ++nextSeq; pending.reset(); ++work;
}
```

BackPressured 必须证明未 append；unknown result 先核对。Partial fanout 保存remainingTargets 或各destination cursor，避免重新发送已成功的目标。LMAX 的经典设计将journal/replication/unmarshal 与 single writer business state 分离。

Aeron Cluster 可承担 replicated sequencing，商业平台能力需核对版本/授权。问：如何避免全局 Sequencer 瓶颈？ 保持排序轻量，batch 与 sparse routing，按业务不变量分片，而非盲目引入 shared atomic 多 writer。

验证： source starvation、claim gap、selective fanout、late marker、leader term change、replay state hash。


### 19.5 为什么全局 ID 不能自动解决依赖 join

设 D1 对事件 101 输出 A，对 102 无变化，对 103 输出 B。D2 看到 lastChanged=101 时，不知道 102 是无变化还是丢了结果。D1 应沿同一有序输出流发布 validThrough=102 的 marker；D2 才能证明已获得该范围所有相关输出。

D1 已到 110 也不保证 D2 能读取版本 107。若只共享一个不断覆盖的 latest-state，D2 可能把未来状态用于旧订单。可传不可变结果、使用版本环/MVCC，或按同一 owner 的明确顺序执行。Watermark 证明完成范围，不能重建已覆盖的历史值。

### 19.6 时间、仲裁和确定性

Nanosecond timestamp 不是唯一性或全序证明。两个事件可同时间戳；不同接收端可不同 first arrival；PTP 误差和网络迟到仍存在。若按 event time 排序，必须规定 lateness window、进度和超迟事件动作。固定等待窗口直接进入延迟预算。

Single writer 能定义观察顺序，但 replay 时也必须恢复该顺序。把各 source 原始日志重新同时播放，可能重现不同 arbitration。若顺序改变结果，保存权威 merge order 或 final decision。

### 19.7 分片键应从不变量推导

Instrument shard 适合 book/pricing，但 account credit 跨 instrument；account shard 适合预占，但 portfolio risk 可能跨 account。每个本地 shard 都正确，不代表全局限制正确。

对可加线性额度，可分配 quota_i，保持 sum(quota_i) <= globalLimit，且每个 owner 的 used+reserved <= quota_i。转移额度需在旧 owner 先撤销可用额并可靠记录，再授予新 owner；pause、重试和 failover 不能复制额度。非线性组合风险需要更强协调或保守可证明的界限。

### 19 · 面试、笔试与 OA

排序域、版本与依赖只有冲突或存在因果依赖的业务操作需要协调顺序。全局 seq 是逻辑顺序，不意味着所有pipeline 必须执行同一个 cycle。Watermark 证明连续进度，不能替代历史数据。

#### Q1　PTP 能不能代替 sequencer？

参考回答　不能。精确时钟仍然无法消除网络迟到。Timestamp 排序需要迟到窗口或进度协议；不同接收者的 first arrival 也可能不同。Sequencer 定义权威顺序。

#### Q2　selective fan-out 如何区分合法 gap 与丢包？

参考回答　per-destination seq 检测该链路传输缺口，global seq 关联业务版本；通过同一FIFO 的 progress marker 证明此前相关消息均交付。

笔试 / Worked example

#### D1 delivered=107，D2 direct input=110，commit=109，独立 D3=103。D2 最远可处理哪个版本？

min(107,110,109)=107。D3 不参与；前提是相同 lineage、完整前缀并且 D2 所需历史状态可访问。D1 当前状态110并不能替代107。

OA / Implementation exercise

#### 实现两输入 ordered dependency join（数据和 D1 result），允许无变化的 progress marker。

维护每流 applied/validThrough，缓存版本化结果，D2 只处理必要依赖齐全的版本。参考附录 C 的最小 join 示例；测试合法 gap、marker overtaking、过期状态、backpressure。

#### OA 深入：设计 selective fan-out 的输入样例

全局 101→A，102→B，103→A/B，104→B。A 的 destination seq 为1、2，B 为1、2、3。router 在处理至104后发送 Marker(104)，该 marker 必须在 A 的103之后到达。A 的 state last changed 可以仍为103，但 valid-through 可推进104。若 A 缺少 destination seq=2，即使收到 Marker(104) 也不能继续。写测试覆盖不同 queue 导致 marker 越过数据、D1 已到110但 D2需要107、旧 epoch 结果混入，以及输出 queue full 时的 pending ownership。


## 20 | Journal / WAL / Event Sourcing

设计问题：保存足以恢复业务正确性的权威信息，并明确持久化边界。

### 20.1 Command、Event、State

Journal 保存历史，WAL 要求先可靠保存恢复日志，再允许受保护状态越过相应持久边界；Event Sourcing 用权威事件定义业务状态。

Command `Reserve(501,200)` 重放时依赖相同决策环境；Event `ReservationAccepted(501,200)` 保存已作出的决定；State `Exposure=900` 保存当前结果但不一定保存历史。应选择足以恢复正确性的输入、外部依据和关键决策，避免既重算又重复应用同一变化。

数据库 redo/undo 与 gateway commit-before-send 相关，但不是同一个协议。

### 20.2 Append-only physical format

```
[Magic][Length][Type/Version][Seq/Term][Source ID/Epoch/Seq]
[Timestamp][Payload length][SBE payload][CRC32C][Alignment]
```

Length/offset 校验、stable wire layout、generation 防旧 segment 残留。CRC 只检测integrity，不证明commit。Segment rotation 预创建/预分配、metadata sync；sparse index每 K 条记录一项，定位复杂度O(log(N/K)+K)。

1亿条、K=1024、16B/entry 约1.56MB。派生 index 可重建，不必每次同步；包含 commit 信息则另当别论。Retention 取同 lineage 下 snapshot、必要 reader、replica 等最早仍需历史，兼顾审计与 active replay。

### 20.3 Linux I/O 与故障模型

| 路径 | 优势 | 风险/约束 |
| --- | --- | --- |
| write/pwrite/writev | 易检查 short write，batch | page cache copy、writeback |
| MAP_SHARED mmap | 直接写映射页 | fault、dirty throttling、SIGBUS |
| O_DIRECT | 绕开普通 page cache（视支持） | alignment、batch、非自动durable |
| io_uring | submit/complete 异步、可重叠 | out-of-order completion、buffer lifetime |

write 成功通常只到 page cache，CPU release 不等于 storage flush。fdatasync 同步数据和必要metadata，fsync 包括相关文件metadata；新文件/rename 还需目录 fsync。msync(MS_SYNC)同步映射区域。设备 volatile write cache、power loss、filesystem guarantees 都需确认。

kill -9 只模拟进程 crash，不是断电。

```
// Single writer, one pre-established segment, contiguous batch.
if (!pwriteAll(fd, bytes, len, offset)) { fault(); return; }
written.store(batchEnd, std::memory_order_release);
if (::fdatasync(fd) != 0) { fault(); return; }
durable.store(batchEnd, std::memory_order_release);
```

真实 pwriteAll 处理 EINTR/short write/offset bounds；sync error 可能 unknown outcome，不能盲目跳过。异步 io_uring 需明确 write→sync dependency，检查 CQE res、保持 buffer 有效。A101-110 done、B111-120 pending、C121-130 done，written=110 而非130；同步仅推进其覆盖的已完成前缀。

### 20.4 Group commit / crash consistency

一次100µs sync 每条提交理论10k/s；100条一批理论1M/s，但每条仍等100µs及 batch wait。使用 maxBytes/maxEvents/maxAge 触发。Torn write/commit marker：先写 payload 后 marker不保证断电持久顺序。可采用数据同步→durable descriptor→descriptor sync，或定义所有完整合法尾部可恢复并靠稳定 ID 处理未知结果。

已提交范围损坏必须停止并从可信副本恢复，不能静默截断。

### 20.5 HFT placement

128B×1M/s×86400=11.06TB/day 单副本。全量 market data 与业务 journal 分开预算。Aeron Archive 若记录权威 business stream，可直接作为物理 journal；raw feed archive 不保留合并顺序。Local sync、remote memory、replicated durable commit 保护不同故障。

Pricing async record；order intent/risk reservation/fill需要明确 recoverable commit。Disk full 冻结 durable/commit，停止新增不受保护的风险；cancel/fill 仍需各自安全协议。 问：write / fsync / quorum 的区别？

分别是 I/O 接受、存储同步、权威一致性提交，不能相互推导。测试： short write、sync error、storage stall、rotation crash、bit corruption、断电、host loss、snapshot rename。


### 20.6 从一批 write 到可恢复承诺的实现步骤

单 writer 分配不复用的 log position，编码 length/version/identity/CRC；处理 short write/EINTR；推进连续 written prefix；完成约定的同步及必要复制；再推进 recoverable commit，最后产生业务 ACK。每个变量都必须标注同一 lineage 下的边界语义。[L2][L3]

异步 I/O 必须保护 write buffer 直到完成，并建立 write 与 sync 的明确先后关系。先看到较大 offset 的 CQE 不证明中间 write 完成；同步操作覆盖哪些已完成数据也需证明。错误路径保留 unknown outcome，不能将可能持久化的请求直接换新身份重试。

### 20.7 Segment rotation 与 manifest 发布协议

在旧 segment 可写空间耗尽前预创建新文件；写入新的 generation/header 并按故障模型同步；可靠发布 manifest/索引元数据，必要时同步父目录；只有恢复器能可靠找到新 segment 后，才把其记录纳入承诺范围。

Atomic rename 保护可见切换，不自动保证断电后目录项持久。若新 manifest 已发布但文件数据未可靠保存，恢复链仍会断裂。恢复器应验证文件长度、generation、checksum 和位置连续性；已提交中段损坏不能当作正常尾部截断。

### 20.8 从容量推导告警和保留策略

200k/s × 256B = 51.2MB/s，单副本约 4.42TB/day；三副本约 13.27TB/day，尚未计索引、文件系统、备份和写放大。若可用 2TB，理想保留只有约 10.85h。压缩比不应直接假定，行情和加密数据可能差异很大。

告警应使用 remaining recoverable horizon：以最早必须保留的 cursor 和增长率估算还有多久触达空间/retention 限制。单看 free disk 百分比可能漏掉 consumer 已接近历史过期的风险。

### 20 · 面试、笔试与 OA

Journal durability 与 crash consistency区分 accepted、written、durable 和 committed。write()/mmap store 不证明断电持久化；同步数据、元数据和目录项各有范围。CRC 不等于 commit。

#### Q1　fsync 每次100µs，为什么 group commit 可提升吞吐却不能把单条延迟变成1µs？

参考回答　100条共用一次同步，摊薄同步成本为1µs/条，但每条仍等待同步完成，还可能等待batch。必须分别衡量 throughput 与 latency。

#### Q2　异步 io_uring write 完成乱序怎么办？

参考回答　用有界 completion tracker 维护连续 written prefix；只有明确覆盖该 prefix 的同步完成才能推进 durable。不能使用最大 CQE seq 作为提交位置。

笔试 / Worked example

#### 写 batch A 101..110 完成、B 111..120 pending、C 121..130 完成。written watermark？如果 CRC 损坏在已提交115处如何处理？

written=110。已提交115损坏不能截断当正常恢复，需要可靠副本或人工故障处理。

OA / Implementation exercise

#### 设计 sparse index + crash scanner：每1024条索引一次 seq→offset。

查找通过 binary search 找前驱索引，再扫描最多1023条；O(log(N/1024)+1024)。验证length/CRC/generation、正确区分已提交损坏与未提交尾部。

#### 追问：能否以 CRC 合法的最后一条 record 直接恢复？

只有在明确协议允许接纳所有完整尾部时才可以，且需要处理未确认请求的 unknown outcome。共识日志必须服从合法 commit history，不能因 CRC 正确而保留冲突的uncommitted suffix。预分配或复用 segment 还要验证 generation、序列连续性和提交描述符。已提交区域损坏必须停机或向可靠副本修复，不能直接 truncate。

#### 笔试进阶：三种崩溃窗口

| 故障位置 | 恢复决策 |
| --- | --- |
| pwrite 后、fdatasync 前 | 记录可能完整，也可能丢失。不要把 write 成功当作断电持久化。 |
| fdatasync 成功、业务 ACK 前 | 客户端结果未知。恢复后用稳定 request ID 查询原提交结果，而不是重新创建业务事件。 |
| 文件同步完成、manifest 发布前 | 新 segment/checkpoint 尚未通过完整发布协议，不允许删除旧恢复链。 |

扩展题：若需要三个 replica 的多数派持久化，且 local durable=108，两个 follower 分别=106、104，则满足多数派持久化的共同前缀为106。还要满足当前 term、权威 lineage 与共识提交规则。


## 21 | Snapshot / Replay / Recovery

设计问题：从一致切点恢复业务状态，并在多个 stage 进度不同的情况下保持可用性。


[FIGURE:checkpoint]

### 21.1 Snapshot vs checkpoint

Snapshot 是逻辑时点状态；Checkpoint 包含状态、权威 log lineage、applied position/next replay、schema/config、checksum、必要 dedup/timer/outstanding reservations。S_n=Replay(S_k,E_{k+1}...E_n)。

若 state@103 但标记105，丢104-105；若 state @105 标记103，可能重复。不能用上游最新seq 代替状态实际 applied seq。

min(110,105,120)=105 只说明共同前缀已处理，不证明当前状态在105。不同版本快照可以构成一致 cut，但要保存或重建必要 in-flight result；若 D2 包含108而其必要 D1 前驱尚不在snapshot，切点不因果闭合。全局快照 =local states + channel states + input positions。

### 21.2 Capture strategies

| 方式 | 正常路径成本 | 复杂度 |
| --- | --- | --- |
| Stop-the-world | 暂停、复制 | 低 |
| Aligned barrier | 多输入对齐等待 | 中 |
| Chunk COW | 首次修改复制、内存竞争 | 中高 |
| MVCC | version chain/reclamation | 高 |
| Unaligned | 保存 in-flight messages | 高 |
| Incremental | dirty chunks/tombstones | 恢复链更复杂 |

2GB 状态以20GB/s复制约100ms，不适合十几微秒 tail；后台写盘并不能消除 capture pause。COW 冻结 immutable root，live 更新时clone 被共享 chunk；单冻结版本额外空间约 fS，需pool/epoch/lifetime 和耗尽策略。fork COW 可能产生页表、page fault 和多线程锁安全问题。

MVCC 读取 <=v 的最新状态；增量 snapshot 必须保存删除 tombstone，定期 full/compact。

### 21.3 Chandy-Lamport 与 aligned checkpoint

经典算法假设可靠 FIFO channel。Initiator 保存 local state 后发 marker；receiver 首个 marker保存 state、该入边 channel 为空，并传播 marker；对其他未收到 marker 的入边记录在途消息直到 marker 到达。跨 queue marker 超车破坏该假设。

Flink aligned checkpoint 等所有输入 barrier，unaligned 保存 buffer 内 in-flight；HFT 可利用更强的共享业务版本和 DAG 简化。 选择未来 v130：sequencer 确保 <=130 的必要事件在 barrier之前；各 D1/D2/D3 到130、完成必要输出并冻结相应 state，立即继续131+。

Snapshot agent 异步写文件、sync、校验；所有必要 snapshot durable 且 v130 已安全提交后发布 durable manifest。D3 独立时可单独checkpoint @150，但恢复 cursor 独立、日志保留需覆盖最早依赖。

### 21.4 Replay merge、RTO、readiness

先建立可补齐的 live 订阅窗口，从 checkpoint position replay，按 authoritative lineage+sequence dedup/reorder；若 buffer overflow 从 log 补齐。B/(μ-λ) 为净追赶时间。Snapshot age30s、load2s、live1M/s、replay3M/s，backlog32M，catch-up16s，合计18s（不含其他阶段）。

μ≤λ 无法追上。RTO 还含 detect/election/fence/session/reconcile。独立 core/shadow state恢复、明确 version cut 与 ownership handoff；不可同时修改同一 book。Recovery scope 应与failure/dependency domain 匹配。

Replay 禁止直接重复外部 send；unknown order 需要 venue reconciliation。状态 hash 必须同版本/配置、canonical field order，不 hash raw C++ padding/pointer；一致 hash 不证明业务逻辑正确。Schema migration 不能盲目补零 outstanding reservation。

问：为何 hot standby 仍需 snapshot？ 备用自身重启/加入/升级及 retention。测试： COW pool full、barrier delay、crash before manifest、replay overlap、schema migration、state hash、oldest unknown request。


### 21.5 Snapshot manifest 的最小内容

| 字段 | 保护的恢复条件 |
| --- | --- |
| checkpointId、formatVersion | 区分代次与解析格式 |
| authority/log lineage | 不混用分叉或其他环境历史 |
| stage applied positions | 状态与 cursor 一致 |
| channel/in-flight descriptors | 重建未完成依赖输出 |
| config/model/schema identity | 使用原语义重放 |
| dedup、pending timers/RPC/effects | 防重复和丢失承诺 |
| file sizes/checksums | 发现不完整文件或损坏 |

Manifest 生效以前保留上一完整 checkpoint；恢复优先选最新可验证且日志后缀仍完整的恢复链。只找文件修改时间最新的 snapshot 不足以判断正确切点。

### 21.6 COW 的成本不止写 snapshot 文件

COW 缩短冻结时的复制，但 live 第一次修改共享 chunk 仍会复制，snapshot reader 也争用 memory bandwidth/LLC。Chunk 太小增加元数据和指针，太大增加复制放大。需要预分配 clone pool，并定义池耗尽时暂停快照、降速或 admission 的动作。

例如状态 4GiB，冻结期间 30% chunk 被修改，一代 snapshot 的额外 payload 可能约 1.2GiB，另加元数据与分配粒度；并发多代可能更高。这是容量模型，实际写集重叠、chunk 大小和快照时长决定结果。

### 21.7 Ready 必须是业务谓词

恢复到某个 log position 之后，还要验证关键 reference data、风险版本、外部 session、未知订单和 execution authority。可以分域 READY：EURUSD ready 不要求独立 analytics 已追上；但依赖该 account 的风险未完成时不能接受其订单。

切换 live 时禁止 replay 直接重放历史 send。恢复的是 pending intent 与状态；是否重新执行必须由外部结果、有效期和当前权限决定。故障期间再次崩溃的恢复应与第一次恢复使用同一协议，不能依赖一次性内存标记。

### 21 · 面试、笔试与 OA

Snapshot 与 Replay快照的逻辑版本必须对应实际状态。多个 stage 的非对齐 snapshot 还要保留在途结果或可靠重建路径。COW 只缩短 capture 暂停，不消除 CPU/内存竞争。

#### Q1　为什么 min(stage watermark) 不能直接作为 snapshot version？

参考回答　它说明各 stage 均处理过该版本，却不保证当前状态仍位于该版本。必须冻结同一未来版本，保留 MVCC 历史，或保存非对齐状态及 channel。

#### Q2　如何实现不停机一致快照？

参考回答　沿有序流传播未来 checkpoint barrier，各 stage 到切点后冻结 immutable root，继续处理新版本，后台持久化并统一发布 manifest。需要处理队列内尚未完成的输出。

笔试 / Worked example

#### Snapshot 比故障早30s，加载2s，live=1M/s，effective replay=3M/s。Load+catch-up？

加载后 backlog=32M；净追赶2M/s；16s replay +2s load=18s。未计故障检测、选举和reconciliation。

OA / Implementation exercise

#### 实现 checkpoint coordinator：收集各 stage snapshot completion，只在所有必要stage 同一 checkpointId/version durable 后发布 manifest。

用 expected stage set、completion bitmap、checksum/lineage 验证，拒绝旧或冲突结果；状态机处理取消/重试，保留旧 checkpoint。测试 stage 重复 ACK、超时、manifest 写失败。

#### 追问：D1/D3 同一 CPU，是否必须一起 checkpoint？

不一定。物理执行单元与 recovery domain 不等价。D1 和 D2 有依赖时，可选统一未来版本barrier；D3 独立时可单独 checkpoint。若共用 journal，retention 至少覆盖所有必要恢复位置。COW freeze 后仍需保证对象生命周期，snapshot manifest 必须在所有必需状态文件durable 后才可生效。

#### 笔试进阶：非对齐 Snapshot 恢复

若仅保存 D1@110、D2@105，而重启清空 SPSC，D2 永远缺少106..110。可选方案：保存这段不可变结果，或者从 D1 较早的可恢复状态重算并按稳定 identity 去重，或者让 D1/D2 在未来版本130分别冻结一致状态。

验收：恢复后 D2 必须得到与无故障运行相同的状态与下一输入位置。D3 独立恢复不应阻塞 D2；journal retention 必须覆盖各 recovery domain 的最早必要位置。测试恢复期间再次 crash、部分 snapshot 文件损坏，以及 replay 与 live 重叠。


## 22 | Replication / Raft / HA / DR

设计问题：故障之前完成恢复工作，保护权威日志与唯一执行权；不将所有数据都放入共识路径。


[FIGURE:fencing]

### 22.1 Failure models and replication

定义 process crash、pause、host/NIC/disk、network partition、rack/power/site、software bug/corruption。Async primary-backup 降低正常路径延迟但可能丢已确认尾部；sync 等待指定 ACK，保护相应单机故障，仍需安全 promotion。

复制 input、log、state、decision、output 分别有不同 determinism 与恢复成本。Chain replication 经典 head→middle→tail 串行传播，tail 确认/读；减少 head fanout，但多个 hop且慢节点影响链，需安全重配置。

| Members | Majority | 可容忍 unavailable |
| --- | --- | --- |
| 2 | 2 | 0 |
| 3 | 2 | 1 |
| 4 | 3 | 1 |
| 5 | 3 | 2 |

Q=floor(N/2)+1，2Q>N；交集本身不够，持久 vote/term、log matching 和 election rule 必须成立。Witness 若不保存完整 log，不等于 full data replica；普通Raft 不可随意增加不复制数据的voting member。

### 22.2 Raft rules

Follower timeout→candidate，currentTerm++、vote self、RequestVote；候选 log 新旧先比较 lastLogTerm再 lastLogIndex；多数票成为 leader。AppendEntries 检查 prevLogIndex/Term，修复冲突未提交尾部。

Leader 直接推进 commitIndex 需 N>commitIndex、log[N].term=currentTerm、matchIndex>=N 的成员达到quorum；当前 term entry 提交可间接提交旧前缀。标准 crash-recovery Raft 持久化 currentTerm/votedFor/log；纯内存协议必须另设安全故障与 rejoin 假设。

三节点并行复制简化 latency=max(local, min(B,C))，须计入相应 durable ACK。Multi-Paxos、VR 使用 ballot/view 和 quorum，不能仅凭名称比较性能。

### 22.3 Split brain 与 fencing

```
Partition: old leader A (term7) | B+C elect term8
A cannot commit new entries, but may retain exchange TCP session.
Execution boundary must reject stale owner/epoch7.
```

Heartbeat timeout 只能 suspicion；pause 和 partition 与远端死亡可能不可区分。本地if(isLeader())send() 存在 check→use race。Fencing token 由权威服务生成，在真正外部资源边界安装并验证；旧队列请求也要失效。若 venue 不支持 token，使用经验证的独占 session、network fencing、STONITH 或统一 execution gateway；后者自身也需 HA。新 epoch 安装成功且旧权限确实撤销后才允许接管。已发送历史操作仍需reconcile。

### 22.4 Active-active、CAP/PACELC、escrow

Dual-active computation 不等于 dual-active execution。A/B feed first valid arrival 可 mask failure；双pricing instance 由 version-aware arbiter 选择 fresh output，需输入/配置/模型等价。

OMS/risk 可双实例计算但单执行权，或按独立 shard active-active。网络分区中不可能无条件同时 linearizable + available；正常路径也有 latency/consistency tradeoff (PACELC)。

共享 credit1000 可预分配 A500/B500，各 owner 独立 reserve；额度迁移必须保护未结reservation 和 fencing；非线性 portfolio risk 不一定可分解。

### 22.5 RPO、RTO、DR

RPO=0 只对明确 acknowledged range 和 failure model。异步 lag5ms、1M/s 当时约5000条未复制，不是最大损失承诺。RTO critical path 包含 detect、elect、catch-up、fence、reconnect、reconcile；zero replay 不等于 zero pause。

光纤约5µs/km 单向传播，10km RTT 下限约100µs，不含设备；跨站点同步不适合许多15µs hot path。Local HA 与远端异步 DR 分开定义，若要求站点 RPO0 必须承担相应远端提交。复制可传播 bug，独立历史备份不可省。 问：比 Raft 更适合 HFT 的方案？

若业务无需逐事件共识，failure masking、preallocated credit、local single writer 更有效；若需要权威一致性，不能只削弱协议。测试 old primary SIGSTOP/resume、minority partition、slow replica、site loss、fencing 与 external outcome。


### 22.6 Raft 的持久状态、RPC 与安全性

经典 crash-recovery Raft 持久保存 currentTerm、votedFor 和 log。Follower 收到合法 AppendEntries，先验证 prevLogIndex/prevLogTerm，再处理冲突后缀并按协议回复；candidate 的 log 新旧先比较 lastLogTerm，再比较 lastLogIndex。只有“日志更长”不能保证有投票资格。[Q1]

多数派交集解释为什么未来选举会遇到旧历史的持有者；但还依赖投票和日志规则。仅有一个多数派 ACK 计数器、一个 leader 心跳和若干文件副本，不是完整 Raft。标准协议假设非拜占庭故障和符合要求的持久化，不能抵御任意恶意节点或所有副本丢失。[Q1]

### 22.7 current-term commit rule 的反例与修复

设旧 term2 的 entry X 暂未提交，后续 leader 再把它复制到多数派。Raft 不允许仅凭这一事实直接宣布 X 提交，因为仍可能存在符合选举规则、携带更高 term 冲突日志的候选者。Leader 必须通过当前 term entry 的多数派复制推进 commit，进而间接提交其前缀。

这条规则与 election restriction、log matching 一起保证 leader completeness。教学伪码 `commit = median(matchIndex)` 缺少 currentTerm 条件，不能当可用实现。Aeron 的 position/leadership term 机制也不能只按变量名字套用经典 index 公式。[Q1][A4]

### 22.8 网络分区下的写入和读取

三节点 A | B,C。A 可能仍自认 leader，却无法获得新多数派；B/C 在合法选举和日志条件下可继续提交。A 本地旧数据能提供 stale read，但不能仅凭角色缓存宣称 linearizable read。线性一致读需要确认当前 authority 并应用到相应提交边界，例如正确的 ReadIndex/lease 协议；lease 还依赖时钟与租期假设。[Q1]

Membership change 也需要安全协议，不能直接把配置文件中的 3 改成 5，同时仍按新多数派计票。经典 joint consensus 过渡阶段涉及新旧多数派；具体实现可采用经过证明的其他变更流程。[Q1]

### 22.9 本地 port 仲裁的适用范围

同一 network namespace 中独占 bind/listen 可作为本地服务互斥，前提是没有允许共享监听的配置。不同 host 可分别绑定同一 port，因此它不是分布式选举。进程 hang 未释放 socket 时其他进程不能据此自动接管，port acquired 也不代表 state ready。

Active-passive 描述运行角色，Raft 描述一致性协议，两者不是互斥选项。轻量 standby 可以从可靠权威历史恢复；cluster 也常只由 leader 对外输出。正确选择取决于数据来源、ACK、故障域和 fencing，而不是“哪个名字更高级”。[L4]

### 22.10 完整 RTO 与跨地域代价

RTO 应测 detect、elect、日志修复、state catch-up、撤销旧执行权、session reconnect 和 unknown-order reconciliation 的关键路径。有些阶段可并行，不能机械把所有均值相加；也不能只公布 election time。

跨地域同步受传播 RTT 下限约束。若交易路径目标 15µs，而同步站点光纤距离 10km，约 100µs 的传播 RTT 下限已超过预算。要么修改一致性/故障目标、调整站点拓扑，要么接受关键路径增加；仅更换更快中间件无法消除物理距离。

### 22 · 面试、笔试与 OA

Consensus、HA 和 fencing区分日志权威、数据副本、状态就绪、执行权和流量路由。3节点多数派容忍1个不可用节点，但真实 failure domain 可能相关。Witness 不自动等同完整副本。

#### Q1　Raft 为什么不能仅凭多数派复制旧 term entry 直接提交？

参考回答　Raft 的直接 commit 规则要求该位置属于当前 term。当前 term entry 安全提交后间接提交前缀；旧 term 的多数副本状态本身不足以防止未来覆盖。

#### Q2　旧 Leader 与 exchange 仍连通时如何防 split brain？

参考回答　在实际执行资源检查新 authority；可使用唯一 gateway、venue 独占 session、网络 fencing 等。旧请求在发送时再次验证，不能只靠先前 isLeader 检查。

笔试 / Worked example

#### 5个完整 voter 中有2个不可用；能否 commit？2个数据节点+1 witness 能否宣称3份数据？

前者剩3个，具备多数派数量（仍需连通、合法状态和协议条件）。后者最多2份完整数据；仲裁与 durability 是不同条件。

OA / Implementation exercise

#### 实现 execution authority state machine，支持 promote(epoch, owner)、validateAndSend。

在 single-writer gate 内安装单调 epoch 和 owner 并验证每个命令。新 leader 开放前确认旧权已撤销。测试旧 epoch pending、SIGSTOP/resume、重启和 token 冲突；仅 toy gate不足以控制外部网络。

#### OA 深入：Leader 暂停再恢复的反例

模拟 A 在检查 epoch7 后暂停，B/C 获得 term8，gateway 安装新 authority8。B 发送合法订单；A 恢复后携带 epoch7 请求，实际执行边界必须拒绝。若旧 A 直接拥有 venue socket 且能绕过 gate，测试应判定架构失败。进一步测试旧 epoch 的 pending queue、已发送尚未确认订单与新 owner 的 reconciliation；新 owner 不应简单将历史已提交意图全部重发。


## 23 | Idempotency / Deduplication / Reconciliation

设计问题：在 ACK 丢失、重复投递和外部结果未知时，实现可验证的单次业务效果。

### 23.1 Semantics and identity

At-most-once 可能丢；at-least-once 可能重复；effectively-once = reliable retry + atomic idempotent effect（有明确范围与可达性假设）。F(F(S,E),E)=F(S,E)，赋值可能幂等但旧version 仍能覆盖新 state。

稳定RequestID=(clientId,clientEpoch,requestSeq)，同 ID 不同参数是 conflict。Payload 相同不代表同一订单。Leadership term 与 business identity 分离，failover 保持 order intent ID。

| Dedup | 复杂度 | 条件 |
| --- | --- | --- |
| High watermark | O(1)/source | 已应用连续前缀，同 epoch |
| Sliding bitmap | O(1) 插入，O(K) drain | 有界乱序 |
| Hash map | 平均 O(1) lookup、O(N) space | 任意稳定 ID，保存 result/fingerprint |
| Versioned state | O(1) direct lookup | 全量状态覆盖语义 |

收到110不能将watermark=max(110,current) 而跳过106。Window W=65536 的bitmap8KiB，128B payload slots 8MiB。100k unique/s×3600s×64B=23.04GB，TTL 必须覆盖 retry/replay horizon 或用持久索引、epoch 拒绝过期请求。

Bloom filter false positive 不能直接丢真实 fill。

```
if (seq <= applied) return Duplicate;
if (seq - applied > W) return OutOfWindow;
auto i = seq & (W-1);
if (occupied[i]) return Duplicate; // same validated epoch
slots[i] = event; occupied.set(i);
while (budget && occupied[(applied+1)&(W-1)]) {
    auto j = (applied+1)&(W-1);
    if (!applyOnce(slots[j])) break;
    occupied.reset(j); ++applied; --budget;
}
```

Single writer、无 wrap、同 seq 内容冲突需校验；applied 仅在原子业务成功后推进。内存bitmap 不是durable state。

### 23.2 Atomic apply、Inbox、Outbox

先持久 dedup 后修改 position 会 missing apply；先持久 position 后 dedup 会 double apply。必须在同一recovery boundary 提交 business effect + identity + result/cursor。

DB transaction 插入 unique event ID 成功时才 update；event-sourced state machine 同一committed event 决定 position 与 dedup，checkpoint 两者一致。Outbox 在同一业务 commit保存输出 intent，dispatcher 可重试，send 后 cursor 前 crash 仍可能重复。

权威 journal 可充当 outbox，避免重复建设。Kafka transaction 可原子提交 Kafka 输出与offset，但 exchange不参与。

### 23.3 Unknown outcome 与 venue identity

Gateway 发 order 后断连，可能未发送、accepted 或已成交。不要换新 ID 重发，也不要因timeout 自动释放reservation。Session seq 与业务 ID 不同；Order Entry 与 Drop Copy 的共同trade/execution identity 需按venue scope 或可靠映射。

Open Orders 中没有订单也不证明从未存在。Trade bust/correction 是新的事件（如Fill+100、Bust-100、Corrected+80），不能当 duplicate。

| 结果 | 行为 |
| --- | --- |
| 已接受/成交 | 恢复原订单与 execution，不重复发 |
| 确认未应用 | 按协议、有效期、权限决定重试 |
| 确认拒绝/撤销 | 释放合法剩余 reservation |
| Unknown | 保留必要风险，查询/reconcile，隔离 |

### 23.4 Risk reservation lifecycle

线性示例 limit1000、exposure600，reserve300→available100；partial fill100→exposure700/reserved200；cancel confirmed→reserved0/available300。

每个 reserve/consume/release/rollback/expiry 操作有稳定 ID；duplicate reserve 返回原reservation/result，不能新建；terminal tombstone 防迟到 retry 复活。实际portfolio 需方向、价格、净额及非线性风险模型。

两订单各80、available100，两个 read-only check 都通过则合计160。并行 D1/D2/D3 计算后，由 authoritative owner validate relevant versions + atomic check/reserve/commit；或采用安全跨 owner 事务/escrow。

风险承诺与 execution intent 最好同一权威提交；若分开，需要可恢复 saga/未完成状态。Fill OMS/position/risk 若由不同 stage 更新，不能假设跨服务原子，需权威事件与版本gating。

### 23.5 Crash window matrix

| 崩溃点 | 恢复动作 |
| --- | --- |
| 请求到达、commit 前 | 相同 request ID 重试 |
| reservation commit、ACK 前 | 返回原结果 |
| reserve 后、intent 前 | 恢复未完成流程并确认释放条件 |
| intent commit、send 前 | 校验时效/权限/风险 |
| send 后、ACK 前 | unknown outcome + venue reconciliation |
| fill received、commit 前 | reliable redelivery/replay |
| business commit、ACK 前 | dedup，不重复 position |
| primary failover | replay、fencing、核对 external state |

对账不应静默覆盖 position；发现差异→定位缺失/重复/冲突→恢复权威execution→提交reconciliation/adjustment event→验证 invariants。Primary=Standby 不证明等于 exchange实际状态。问：outbox 是否 exactly-once exchange？

不；外部副作用需venue 配合、稳定身份、fencing、reconciliation。

### 23.6 实例：Request 501 的完整可恢复生命周期

| Event | Exposure | Reserved | 处理结果 |
| --- | --- | --- | --- |
| Initial state (limit 1000) | 600 | 0 | Available 400 |
| Reserve 501, quantity 300 | 600 | 300 | Accepted，stable reservation R501 |
| ACK lost / retry 501 | 600 | 300 | 返回 R501，不重复reserve |
| Fill F1, quantity 100 | 700 | 200 | 原子记录 execution ID |
| Drop Copy repeats F1 | 700 | 200 | 已处理，忽略业务增量 |
| Cancel request sent | 700 | 200 | Pending，保留剩余reservation |
| Cancel confirmed | 700 | 0 | 释放剩余200，保留terminal record |

此表假设单方向线性风险且cancel 确认已包含相应成交边界。真实系统需要处理迟到fill、cancel/fill race、trade bust、价差及非线性exposure。多个维度同时改变时，不能让 D1 已扣减而 D2/D3永久停留在旧版本，输出 gate应验证所有必要的状态与commit 边界。

若需要跨owner 协议，应将每个未完成动作与恢复决策记录到权威日志。


### 23.7 Dedup 存储必须回答的四个问题

身份 scope 是什么、同 ID 不同参数怎么办、结果保留多久、过期后旧请求如何处理。只保存 seen=true 会让客户端无法恢复原结果；只保存短 TTL 又允许重试窗口之外的重复执行。可通过持久结果索引、client epoch 和明确过期拒绝协议限制容量。

Dedup 不是对 payload 做 hash：两笔参数相同的合法订单可以是不同业务。Hash 可用于同 ID 参数一致性检测；对高影响操作不能仅因 hash 碰撞假定相同，需要符合风险要求的比较策略。

### 23.8 Not Found 不一定是最终失败

订单已进入 queue、事务仍执行或查询副本落后时，查询可能暂时返回 Not Found，而原请求稍后提交。最终未执行需要权威终止规则：例如与提交在同一原子身份上竞争的 durable rejection/tombstone，或由权威提交者强制检查的有效期。

客户端自己的 timeout 不会自动撤销服务端工作。对于外部订单，更不能因为本地表里没有记录就生成新 ID 再发。必须区分 Unknown、Pending、Committed、Rejected、Definitively Not Executed。

### 23.9 Reservation、成交与修正事件的闭环

Reserve(300) 后 Fill(100) 应把相应占用转为实际 exposure；剩余 200 在 cancel confirmed 后释放。重试 release 必须幂等，late accepted 不能复活已终止订单。若 Fill correction 将 100 改为 80，应按权威规则产生补偿变化，而不是粗暴覆盖历史。

实际可用额度不是简单 sum(qty)：方向、净额、价格、FX 转换和 portfolio 风险模型都可能改变计算。线性例子仅展示状态生命周期。若 risk 与 trade DB 是两个 owner，使用可恢复 pending workflow/outbox/reconciliation；不能假设一次 RPC 已经跨系统原子提交。

### 23 · 面试、笔试与 OA

幂等、Reservation、对账Timeout 是 unknown outcome，不是失败。可靠性必须覆盖 input ID、业务原子提交、外部执行权和对账。去重条目清理受 retry/replay horizon 约束。

#### Q1　为什么 dedup 与 business update 必须具有同一恢复边界？

参考回答　先保存 ID 后崩溃可能丢业务效果；先保存状态后崩溃可能重复应用。用同一事务或同一 committed event + consistent checkpoint 重建。

#### Q2　Gateway 发送订单后 ACK 丢了，能否自动释放 risk？

参考回答　不能。可能已经接受、成交，甚至不在 open orders 列表。保留必要额度，按 venue session、drop copy、状态查询、稳定身份及 fencing 对账。

笔试 / Worked example

#### Limit=1000，Exposure=600，Reserve300，重复 Reserve 同 ID，Fill100，同一 Fill经 drop copy 重复，Cancel confirmed。最后 exposure/reserved？

Reserve 一次后 600/300；Fill一次后700/200；重复 Fill 无变化；cancel 确认释放剩余200，最终700/0，可用300。线性风险模型。

OA / Implementation exercise

#### 实现可重试 Risk Reservation engine：reserve(requestId,qty)、fill(execId,reservationId,qty)、cancel(cancelId,reservationId)。

参考附录 C。每个 ID 保存原结果或冲突指纹，Single Writer 原子逻辑更新，检查非法数量。平均 O(1) hash；空间受 ID horizon 限制。生产需 journal/commit/recovery 及 venue 对账。

#### 追问：风险状态可否用 sequence 去重替代所有 business ID？

仅在同一权威连续序列域、无重号且对应业务状态原子提交时可以压缩为 high watermark。不同来源的同一 Fill 可能具有不同 session seq；仍需 canonical execution identity。终结reservation 的 tombstone 不能随意删除，因为迟到的 Reserve retry 可能重新占用额度。若venue correction 或 late fill 与 cancel 确认冲突，应恢复权威顺序及状态，不应将它们当成普通重复。


## 24 | Complete HFT Messaging Architecture & Benchmark

设计问题：在约15µs级 pricing 与毫秒级 trading 目标下，如何构造统一但不隐藏可靠性差异的 C++runtime？

### 24.1 分离五个逻辑 Plane

Data plane：行情、计算、快传输；Authority plane：权威排序、reservation、commit、execution ownership；Recovery plane：snapshot/replay/reconcile；Control plane：订阅、路由、配置、所有权；Distribution plane：下游。

它们是逻辑职责而非必然独立服务。权威 reservation/intent/fill 进入相应日志；不是所有行情tick 必须 consensus。若决策采用 fast-path pricing，记录实际 price/model/config/risk versions 及足够审计数据。

| 架构 | 优势 | 局限 |
| --- | --- | --- |
| A single-process | 最短候选路径、native events | 进程故障域大 |
| B shared-memory multi-process | 独立部署、IPC | host/NUMA 仍共享 |
| C distributed sequenced | 权威 log 与恢复 | 网络/提交成本 |
| D hybrid | 按语义选择成本 | 组合协议复杂 |

### 24.2 Technology selection

| 边界 | 候选 | 语义 |
| --- | --- | --- |
| same thread | direct call | 无 queue hop |
| cross thread | SPSC / Disruptor | volatile handoff / broadcast |
| same host IPC | Aeron IPC | shared term log |
| low-latency network | Aeron UDP / venue transport | flow control、retransmit |
| history | Archive / persistent log | replay、retention |
| authority | Aeron Cluster / 成熟consensus | committed log / RSM |
| enterprise distribution | Kafka 或 Solace | log / broker delivery |
| serialization | native / SBE / Protobuf | 同 ABI / hot wire / control |

统一 try_publish 的 Accepted/BackPressured/NotConnected/Closed/Error，不能统一承诺为durable。

Capability-specific interfaces: Publisher、ReplayReader、Journal、CommitTracker、ExecutionAuthority；TransportPosition 需 scope/unit/epoch，不将 byte position 当seq。

### 24.3 Logical processor、ownership、subscription

```
while (running.load(std::memory_order_relaxed)) {
    std::apply([](auto&... a){ (a.async_run(), ...); }, agents);
}
```

每个 agent bounded/nonblocking；空转、yield 策略按 SLA。Run-to-completion 理想容量1/sum(t)，pipeline理想1/max(t)，单条仍承担 sum(t)+handoff+queue。D1/D3 共 core 可复用lookup，但 D1 应尽早 publish 给D2；D3 不能长期阻塞 duty cycle。

8×8 SPSC、4096×64B=16MiB slot storage，另有 headers/payload pool；sparse graph 按真实 route 建队，降低轮询。共享 immutable handle=(pool,slot,generation)，refcount/cursor/epoch/owner ACK 回收；小消息复制可能更快。

Subscription cold path 规划 route、在版本 V 安装、初始化所需 state 再激活；unsubscribe 在V 停止新 routing、正向 retirement barrier drain、独立 control channel 返回确认、最后释放引用。共享计算节点需 refcount/依赖计数，避免取消 A 误伤 B。

Data plane 保持DAG，不限制 control plane 反馈。Route version 与 source/business/destination seq 分离。

### 24.4 Trade critical path 与性能预算

Decode/session validation→stable intent→risk compute→authority validate/reserve→commit intent→fenced send→execution receive→atomic apply→distribution。

假设 decode1、IPC2、risk5、reserve2、commit8、queue1、send2µs，串行21µs（不含exchange RTT），非实测；不能将独立 p99.9 相加作端到端分位。只能重叠无因果依赖工作；commit 必须等实际 reservation decision 的情况不可随意并行。

部署：NIC locality、CPU pinning、NUMA first touch、SMT/LLC/IRQ isolation、preallocation、hugepage 按实测；先 lscpu -e、numactl --hardware、lstopo、ethtool -S eth0、/proc/interrupts。

Journal/Recovery独立执行资源，仍需验证共享 LLC/memory/NIC/storage 干扰。

### 24.5 Benchmark methodology

Microbenchmark → component → pipeline → end-to-end → fault/recovery。Open-loop 按计划时间发请求，记录排队、超时、拒绝，避免 coordinated omission；closed-loop 会因 stall 停止发请求。容量定义是在 p99.9 SLA、正确性、drop/reject 限制下的持续最大 offered load，不是最大吞吐。

Burst 3M/s 对1M/s、10ms 新增20k条，128B约2.44MiB，尾部排队约20ms、正常0.5M/s恢复40ms。测不同 payload、fanout、cross NUMA、burst、slow reader、storage stall、degraded mode。

记录端到端与各阶段分布、oldest age、queue depth、lag、duty cycle、backpressure；跨机器 PTP/PHC、计时误差，单机 TSC 校验。perf stat/record/c2c、Intel PT、eBPF/ftrace/USDT、HdrHistogram；不可只看平均延迟。

### 24.6 Build vs buy / implementation roadmap

自研业务差异：logical processor、SPSC/ownership（可先用成熟实现）、partitioner、dependency join、selective fanout、subscription retirement、order book、risk/OMS、dedup/reconciliation。

优先复用成熟可靠 UDP、archive、consensus、FIX engine、codec generator、broker；不要为了统一接口重新实现全套Aeron/Kafka。

实现顺序：single-host runtime→state owner→sequencer→join/fanout→subscriptions→journal/replay→checkpoint→hot standby/fencing→venue reconciliation。

```
runtime/ memory/ messaging/ sequencing/ pipeline/ subscription/
journal/ recovery/ ha/ trading/{market_data,pricing,risk,oms,execution}/
observability/ benchmarks/ fault_injection/ tests/
```

验收不变量：已提交业务不丢、相同业务 ID 不重复产生 effect、旧 owner 无法发新单、未知订单保留必要风险保护、snapshot/replay 与权威历史一致。

故障测试覆盖 queue full/partial fanout、source gap/epoch、disk error、torn write、leader pause/resume、network partition、ACK lost、fill/cancel/correction、reservation retry 和schema evolution。

面试结论： Low latency is not achieved by eliminating all coordination, but by eliminating unnecessary coordination. 先定义业务不变量与故障模型，再最小化必要串行化、数据移动和同步提交范围。


### 24.7 从业务不变量推导参考架构

Market Data 到 Pricing 可以使用 single writer、SPSC/Aeron 和可重建状态；对客户成交、reserve 和外部执行，先确定哪个组件拥有最终决定权，再安排 transport、journal 和 HA。已有可靠 DB 事务可承担权威边界，中间每个 hop 不必再建立独立共识。

[FIGURE:architecture]

此图是设计候选：定价流和控制面更新都需版本与 freshness；交易结果进入权威历史，随后分发给风险、trade capture 和 analytics。外部 hedge 若在 venue 先产生事实，其恢复不能仅依赖内部 LP trade DB。

### 24.8 统一 benchmark 的测量边界

| 比较问题 | 公平的完成边界 | 应报告 |
| --- | --- | --- |
| 本地通信成本 | publish 到对端应用读取 | core/NUMA、payload、poll 策略 |
| RPC 代价 | 请求计划发送到业务响应 | 在途数、负载、timeout、TLS |
| 存储可靠性 | 请求到约定 durable ACK | sync、设备、故障模型 |
| HA 恢复 | 故障发生到安全接受新业务 | RPO、RTO、unknown outcome |

测量同一 event 的端到端延迟，不能把不同消息的阶段分位数相加。报告 offered/admitted/completed rate、reject、drop、oldest queue age 和 retry amplification。提前写明 p99.9 在单次窗口中对应多少样本；例如只有 1000 条时，尾部估计很不稳定。

### 24.9 故障注入验收表

| 注入 | 必须成立的不变量 | 重点证据 |
| --- | --- | --- |
| send 后丢响应 | 不新建重复业务 | 原 ID 结果与 dedup |
| leader SIGSTOP 后接管 | 旧 owner 不能继续执行 | 实际发送边界拒绝记录 |
| disk stall/full | 不推进虚假 commit | durable lag、admission |
| subscriber 落后窗口 | 缺口显式恢复 | lineage、连续 applied |
| snapshot 半写/manifest crash | 旧恢复链仍可用 | 文件校验与 cursor |
| replay 期间再 crash | 不漏事实、不重复外部操作 | state hash + venue 对账 |
| RPC timeout + late accepted | reservation 不遗失 | unknown workflow 与最终结果 |

优先验证业务不变量，然后优化 transport 细节。平均 RTT、相同 state hash 或集群显示 healthy，单独都不能证明这些条件。

### 24 · 面试、笔试与 OA

架构设计与性能验证先定义 latency scope、load、消息大小、fanout、故障模型、RPO/RTO。把必须串行的authority 和可并行的计算分离。组件微基准不能代替 open-loop 端到端与 fault injection。

#### Q1　什么时候 run-to-completion 比多 pipeline 更好？

参考回答　当单核容量足够、状态局部性重要且跨核 handoff 显著时，RTC 可以降低单消息延迟。Pipeline 适合容量、独立执行或隔离，但增加 queueing 和依赖成本。

#### Q2　怎样回答“设计一个 p99.9<10µs 的平台”？

参考回答　先明确 measurement boundary、offered load、burst、payload、硬件与可靠性，再建立 latency budget 和 candidate architecture，最后实测。不能凭某产品宣传直接承诺SLA。

笔试 / Worked example

#### 4 stage 固定耗时 1、2、4、1µs，忽略 handoff。单核 RTC 与四核 pipeline 的理论throughput？单消息最短计算延迟？

RTC 1/8µs=125k/s；pipeline 1/4µs=250k/s；单消息仍需8µs计算，再加队列与 handoff。吞吐改善不等于单消息延迟改善。

OA / Implementation exercise

#### 系统设计 OA：多源报价与交易输入、D1/D3 同核、D2 依赖 D1、支持订阅和取消、恢复与故障测试。

写清接口 contract、业务域和版本、queue full 策略、订阅安装/退役 barrier、commit gate和 reconciliation。画数据/依赖/部署/恢复四张图，提供 open-loop 测试与故障矩阵。

#### 系统设计追问：2ms client-facing 与 15µs pricing 能否共享同一个队列？

可以在明确容量与调度隔离时共享某些基础设施，但两者不同 SLA 与 failure domain。定价的完整状态可按 key 覆盖，trade/reservation 不允许静默丢弃；若共用 FIFO，慢 journal 或长业务处理可能制造 HOL blocking。优先测量 shared resource contention；按业务语义拆分队列、budget 与 admission，最后根据实测决定是否合并物理执行单元。


## 25 | gRPC Architecture & RPC

设计问题：如何把远程服务调用接入微秒级 C++ Trading Runtime，同时保留明确的 Deadline、Backpressure、业务提交和恢复语义？

### 25.1 RPC 的定位与协议栈

gRPC 是类型化的远程调用框架。常见组合为 Protobuf IDL 与消息编码、gRPC runtime、HTTP/2、TCP，以及可选 TLS/mTLS。Protobuf 并非唯一理论可用的编码；RPC 的服务接口、传输和序列化需要分别理解。

[FIGURE:grpc]

本地函数调用通常只有调用方与被调用方的进程内失败；RPC 还必须处理网络分区、连接断开、远端已经执行但响应丢失等部分故障。不能将远程调用当作普通函数调用来推断正确性。

### 25.2 四种调用模型

| 模式 | 请求/响应 | 交易系统例子 |
| --- | --- | --- |
| Unary | 1/1 | Reserve、QueryOrder |
| Server streaming | 1/N | Position Update |
| Client streaming | N/1 | 历史数据上传 |
| Bidirectional streaming | N/M | 持续 Risk 请求与响应 |

Unary 通常复用 channel/connection；streaming 主要摊薄每次 RPC 生命周期成本，不消除每笔业务的必要 RTT。

### 25.3 Channel、Connection、Stream、Message

Channel 是访问服务的逻辑对象，可以根据解析及负载均衡策略使用一个或多个 subchannel /connection。普通 gRPC over HTTP/2 中，一个 RPC 对应一个 HTTP/2 stream；一个 stream 内可包含多个 gRPC message。不同 stream 的 DATA frame 可以交错发送，但各方向 stream 内消息保持顺序。

 HTTP/2 缓解了 HTTP 应用层的请求阻塞，但 TCP 丢包后需要恢复连续字节，后续字节可能同时影响多个 stream（TCP-level HOL）。Aeron UDP 也会在可靠有序的单个 stream 中等待缺失数据，区别在于隔离粒度和恢复路径。

### 25.4 gRPC message framing

gRPC message prefix = 1B compressed flag + 4B big-endian length；随后为 payload。

一条未压缩的 32 B message 的 prefix 为 00 00 00 00 20。HTTP/2 frame header 为 9 B，但DATA frame 与 gRPC message 不一一对应；一条消息可能跨多个 frame，一个 frame 也可能携带多条消息。TCP 读取边界同样不等于消息边界。

解析器必须累计 5-byte prefix，先验证 flag、长度上限和可用字节，再交付 payload；拒绝超长输入，避免整数溢出。压缩消息需要根据协商的编码处理，并限制解压后的大小。

笔试 / Framing 32 B payload + 5 B gRPC prefix = 37 B。如果恰好用一个不带 padding 的 DATA frame，则该frame 占 46 B（再加 9 B header）。不包括 HEADERS、trailers、TLS、TCP/IP 等开销，不能当作完整 RPC 的 wire size。

### 25.5 定义 Risk Service

IDL 生成强类型消息类、客户端 Stub 和服务端接口。使用稳定的业务请求身份；同一身份重试不能创建另一笔 Reservation。下面仅展示简化的 Schema，价格、方向、精度与完整 scope 需要按业务补足。

```
syntax = "proto3";
package trading;
service RiskService {
  rpc Reserve(ReserveRequest) returns (ReserveResponse);
  rpc RiskStream(stream ReserveRequest)
      returns (stream ReserveResponse);
}
message ReserveRequest {
  uint64 client_id = 1;
  uint64 request_id = 2;
  uint64 account_id = 3;
  sint64 quantity = 4;
  uint64 expected_version = 5;
}
message ReserveResponse {
  bool accepted = 1;
  uint64 reservation_id = 2;
  uint64 committed_version = 3;
  string reject_reason = 4;
  uint64 request_id = 5;
}
```

使用 protoc --cpp_out 生成消息代码，使用 --grpc_out 和 grpc_cpp_plugin 生成 Stub /Service。字段编号不应重新用于其他语义，删除字段应保留编号。

### 25.6 C++ 的三种执行方式

| API | 执行方式 | 注意事项 |
| --- | --- | --- |
| Synchronous | 调用线程等待 | 管理接口可用，避免阻塞 hot loop |
| Completion Queue | 提交后处理 completion tag | 对象寿命、预算和 shutdown |
| Callback / Reactor | runtime 回调 | 可能并发，避免直接改 owner state |

### 25.7 在 async_run() 中集成 gRPC

将 I/O completion 与业务状态所有权分离。同步 RPC 若阻塞同时处理行情、成交和控制事件的Logical Processor，会直接放大尾延迟。可以在独立 gRPC I/O Agent 中处理异步完成，再以SPSC（单 producer）或正确的 MPSC adapter 交付给业务 Owner。


```
std::size_t pollCompletions(std::size_t budget) {
    std::size_t work = 0;
    while (work < budget) {
        void* tag = nullptr;
        bool ok = false;
        auto r = cq_.AsyncNext(&tag, &ok,
            gpr_time_0(GPR_CLOCK_MONOTONIC));
        if (r != grpc::CompletionQueue::GOT_EVENT)
            break;
        handleCompletion(tag, ok);
        ++work;
    }
    return work;
}
```

以上是示意代码（需要实际生成的 Stub、gRPC headers 和 completion handler），未链接gRPC 测试。ClientContext、reader、response、status 和 tag 所属 CallState 必须保持有效直到对应完成事件。shutdown 时停止新提交，取消或完成在途调用，关闭并 drain CQ。

Callback / Reactor 方式中，独立 reaction 可能并发。通常每个方向只允许一个 Read 或 Write 在途；对象释放必须遵守 OnDone 等生命周期规则。若多个 callback thread 同时投递完成事件，不能假设共享队列是 SPSC。

Runtime 约束Async 不等于 lock-free 或无阻塞。立即到期的 AsyncNext 只避免有意等待事件，并不证明runtime 内部锁、系统调用与调度成本满足微秒 SLA；测量 duty cycle 和 p99.9。

### 25.8 HTTP/2 Flow Control 与应用背压

HTTP/2 对 DATA 使用 stream-level 和 connection-level flow control。某个 stream 有可用credit，并不代表 connection 也有可用 credit。大 Reference Data transfer 可能与 Risk RPC 竞争共享 connection window、发送缓冲及 TCP 带宽。

可以按业务类别隔离 channel / connection，但要验证是否真正创建独立连接；多个 channel 在某些配置下可能复用 subchannel。窗口更新表示传输层消费能力，不代表业务 commit。应用仍需限制最大在途请求、队列容量、最老请求 age 和未完成风险占用。

#### 计算一：窗口与 RTT

在简单固定窗口、credit 需一个 RTT 返回的模型中，吞吐量上界近似 W / RTT。若 W=64 KiB，RTT=100 µs，则约 655.36 MB/s（十进制），忽略 framing 时每条 128 B 消息约 5.12 M/s。实际受 TCP cwnd、链路带宽、更新策略与 CPU 限制。

#### 计算二：Little's Law

稳定系统 N=λL。平均 RPC latency=100 µs，单个串行调用最多约 10,000/s；16 个在途调用的理想容量约 160,000/s。前提是平均延迟不随并发变化且服务端有足够容量。并发提高throughput，不自动降低单次 latency。

### 25.9 Unary 与 persistent streaming

| 维度 | Unary | Bidirectional streaming |
| --- | --- | --- |
| 生命周期 | 每次 RPC | 长期共享 RPC |
| 关联 | 每个 call | 应用 RequestId |
| Deadline | 每次调用 | 整个 stream；单消息另设 |
| 恢复 | 重试/查询单请求 | 重连、cursor、未完成请求 |
| 负载均衡 | 可按 RPC 选后端 | 已建立 stream 通常绑定后端 |

只有能处理超时、迟到响应、取消和重连后的关联，才应扩大并发窗口；Unknown Outcome 不能随 transport slot 一起丢弃。

### 25.10 Deadline 与业务提交

Client 应按端到端预算设置 deadline。Deadline Exceeded 或 Cancelled 并不证明远端没有执行。Cancellation 可以通知服务端停止后续工作，但不能自动撤销已经提交的 Reservation。


| Status | 业务处理原则 |
| --- | --- |
| OK | 检查业务 accepted/reject |
| DEADLINE_EXCEEDED / CANCELLED | 可能已执行，保留必要风险并核对 |
| UNAVAILABLE | 仅在业务允许时以原 ID 重试 |
| RESOURCE_EXHAUSTED | 有界 admission/backoff |
| ABORTED / FAILED_PRECONDITION | 验证版本和前置条件 |
| INVALID_ARGUMENT / INTERNAL | 修正或报警；副作用仍需核实 |

gRPC 可按 service config 提供 retry；收到 response headers 后通常到达 gRPC retry 的committed boundary。这不是 Journal、Raft 或业务 Commit。对 Reserve / SubmitOrder /ApplyTrade，必须由权威状态机将稳定请求 ID、参数一致性、业务效果和结果纳入同一可恢复边界。

Crash window客户端无 ACK：可能未发送、未执行、已执行未提交、或已提交但响应丢失。重试使用原 ID；如仍无法判断，则进入 Reconciliation，而不是生成新 ID 或立即释放额度。

### 25.11 gRPC 与其他中间件

| 技术 | 主要模型 | 恢复边界 |
| --- | --- | --- |
| gRPC | typed RPC / HTTP/2 stream | 应用 journal、dedup、resume |
| Aeron | IPC / UDP stream | transport repair；Archive/Cluster 增加其他保证 |
| ZeroMQ / NNG | brokerless patterns | 应用定义权威恢复 |
| Kafka | broker partition log | 历史与 offset；非外部交易原子性 |

### 25.12 Risk RPC 的架构优化

假设 Check → Reserve → Commit 是三个串行 RPC，即使复用连接，网络路径仍至少需要三个必要的往返。在权威 Owner 内合并 Check + Reserve，可减少 RTT 且消除检查与占用之间的TOCTOU。先验证原子风险约束，再决定哪些计算可以下放。

本地 reservation 只适用于独立约束或已安全分配的额度。跨 account / currency / portfolio 的共享约束仍需权威协调，不能以订阅缓存的最新值替代原子承诺。失效、过期或版本不完整时应拒绝或降级。

### 25.13 HA 与 streaming recovery

gRPC 的 reconnect、health checking、load balancing 不等于共识。长连接断开后，通过{subscriptionId, sourceEpoch, lastAppliedSequence} 请求恢复；服务器从权威日志补齐历史、处理 overlap 与 gap，再切换 live。若历史不足，返回一致 snapshot 及其 cursor。Stateful RPC路由必须尊重 owner / leader；不能依靠 round robin 自动实现业务 HA。

### 25.14 Benchmark 设计

比较 direct call、SPSC request/reply、Aeron IPC/UDP、gRPC unary 和 streaming，统一 payload、业务计算、完成语义、并发和 TLS。不能用 offer 耗时比较 remote RPC RTT。

| 实验 | 测量 |
| --- | --- |
| warm connection | p50/p99/p99.9、CPU、allocation |
| open-loop/burst | queue age、reject、timeout、retry amplification |
| shared connection | HOL、window contention、独立连接对照 |
| server stall/reconnect | Unknown、稳定 ID、恢复正确性 |
| CQ/callback | duty-cycle gap、线程竞争、吞吐和延迟 |

### 25.15 面试问答

Q1　HTTP/2 是否消除了 HOL Blocking？只缓解 HTTP 应用层阻塞。TCP 共享字节流丢包时，多个 HTTP/2 stream 仍可能被阻塞。

Q2　Async 与 streaming 是否降低 RTT？Async 允许重叠多个请求；streaming 摊薄 RPC 生命周期成本。两者都不能消除必要网络往返和业务依赖。

Q3　gRPC timeout 后如何安全重试 Reserve？使用同一个业务请求 ID，原子记录业务效果与结果；对于未知结果查询或对账，不创建新Reservation。

Q4　如何接入单写者 C++ runtime？异步 I/O / completion adapter 与 State Owner 分离；有界 poll budget、正确队列拓扑和CallState 生命周期。

参考：Core concepts · C++ best practices · Performance · Deadlines · Retry · Wire protocol

### 25.16 OA：Async RPC Manager（45-60 分钟）

题目。 实现有界在途请求管理器，支持 submit、onResponse、expire、duplicate response、late response。每个业务请求使用稳定 ID，传输 slot 可复用；要求查找平均 O(1)，能够在不阻塞其他 Agent 的情况下处理过期请求。

#### 参考数据结构与核心不变量

使用固定容量 slot array + free list，Hash Map 从 Request ID 定位 slot；min heap 或 timing wheel 管理 deadline。每次复用 slot 增加 generation。Timeout 从活动表移除，但业务Unknown Outcome 必须交付可靠的 reconciliation store，不能将其视为失败。收到 response时验证 ID、slot generation 和 session/attempt scope。

```
// Single owner; pseudocode (not a full gRPC program).
struct Token { uint32_t slot; uint64_t generation; };
void onResponse(Token t, RequestId id, Response r) {
    auto& s = slots.at(t.slot);
    if (!s.active || s.generation != t.generation
                  || s.id != id) {
        reconcileLateResponse(id, r);
        return;
    }
    // Complete or persist the outcome before releasing slot.
    if (recordResult(id, r)) release(t);
}
void expire(Token t) {
    auto& s = slots.at(t.slot);
    if (!s.active || s.generation != t.generation) return;
    if (recordUnknownOutcome(s.id)) release(t);
}
```

复杂度：hash 查找平均 O(1)，heap 插入及删除 O(log N)，批量过期 K 个 O(K log N)；固定 slots为 O(N)。若采用 lazy heap deletion，必须定期清理或使用可删除 heap，防止过期索引无限增长。Unknown Outcome store 的容量与恢复策略独立设计；不应因内存满而静默遗失承诺。

### 25.17 OA 测试、笔试与进阶追问

#### 必须覆盖的测试

| 测试 | 预期 |
| --- | --- |
| N 个 active 后再 submit | 明确 backpressure |
| 响应乱序/重复 | 只完成对应请求一次 |
| timeout 后 slot 复用 | 旧响应不修改新请求，核对旧结果 |
| 同 ID 不同 payload | conflict |
| failover | 稳定 ID 恢复，不重复 reserve |

#### Worked example：Timeout 与 ABA

容量 N=2。请求 A 取得 slot 0 / generation 7；A 超时，先记录 Unknown Outcome，再释放slot。请求 B 复用 slot 0 / generation 8。迟到的 A response 携带旧 token：generation 不匹配，因此不能修改 B。它仍可能是 A 已提交的权威证据，需转入 A 的核对流程。若 token 只含slot index，便会产生典型 ABA 型误匹配。

#### 笔试：并发与 deadline budget

目标 80,000 RPC/s，平均 latency 250 µs，则平均在途量为 20。若希望维持 32 个 slot 的上限，不能简单据此保证 p99.9 或突发可用性；必须考虑排队、突发、deadline、重试和未知结果存储容量。32 / 250 µs = 128,000/s 只是固定平均服务时间模型的理想上界。

#### 进阶追问

如果 response 已到达但 completion queue 满，能否直接丢弃？不能丢失权威业务结果。应提供有界 pending completion、上游流控或可恢复的结果查询路径，并避免在 runtime callback 中无界等待。若服务端已经提交而 client crash，则依赖稳定身份和可恢复结果存储，不依赖旧进程内 slot。

限制：此处为 OA 设计及伪代码，未编译或链接 gRPC；实际 durable result store、异步发送状态机、取消协议与跨主机安全性需要单独实现及验证。

### 25.18 gRPC 提供 discovery 机制，不代替业务 registry

gRPC 提供 name resolution、service config、load balancing、health checking 等能力，支持 DNS、自定义 resolver 和 xDS 等路径。它不会自动提供完整的服务注册数据库、topic catalog、owner election 和业务恢复状态。[G2][G3]

团队现有 registry 可以继续作为 source of truth，给 resolver 供 endpoint/version/health 信息；也可输出连接配置给 Aeron/Solace adapter。需要防止旧 incarnation 注册覆盖新实例，watch 断开后执行全量 resync，并把 transport healthy 与 business ready 分开。

### 25.19 Retry、hedging 和业务幂等

gRPC 有透明重试和可配置重试策略，不应表述为“默认自动重试所有失败”。Transparent retry 范围受运行时已知的处理阶段限制；method retry policy 决定更多重试行为。其 runtime committed boundary 不是业务 DB/Raft commit。[G4]

Reserve、SubmitOrder 不能仅因 UNAVAILABLE 就换新 ID。多个 retry 层还会相乘：应用最多 3 次、runtime 每次最多 3 次，最坏可能产生 9 次尝试。Hedging 更可能并发击中多个后端，因此必须先证明副作用幂等、owner 路由正确并限制放大。只读查询也需考虑成本和时效。

### 25.20 C++ Completion Queue 的停机和背压闭环

停止新 admission；对在途调用按策略取消或等待；消费全部合法完成事件；只有运行时不再引用 CallState 后才释放对象。不能在调用 cancel 后立刻删除 tag。若 completion 交接队列满，保留 bounded pending 或用可恢复结果查询补齐，不可丢失权威响应。

多个 callback thread 向同一业务 owner 投递时，需要 MPSC 或每 producer 一条 SPSC。若直接从回调修改 state owner 的数据，异步接口反而破坏单写者不变量。Async、CQ 和 streaming 是执行模型选择，不证明内部没有锁、调度或分配。[G5]

### 25.21 什么时候保留 RPC，什么时候改为 streaming

只读 pricing 查询若可以用版本化完整状态本地判断，streaming 可消除每笔查询的因果 RTT。Check-and-reserve 会改变共享权威状态，订阅其观察值不能代替原子预占。RFQ/on-demand calculation 则可能需要新的计算请求，应根据截止时间和业务语义保留请求响应。

结论置信度高：减少必要往返依赖比只优化序列化更能改变延迟下界。具体采用 gRPC、Aeron request/reply 还是 Solace runtime，属于需测量的工程选择；没有本平台 benchmark，不能声称固定快多少微秒。[G6]


## 26 | 通信 Framework、服务发现与订阅生命周期

设计问题：统一业务接口，同时保留各 transport 的真实语义；让服务发现、RPC 和订阅在重启、超时和切换时可恢复。

### 26.1 四层设计及能力协商

业务层定义 QuoteSubscription、CheckAndReserve、OrderStatus 等有意义的操作；runtime 维护关联、期限、恢复和完成结果；adapter 负责 SPSC/Aeron/Solace/gRPC；控制面管理服务身份、schema、endpoint 和权限。把所有 transport 包装成 `send(bytes)` 太弱，包装成假装完全等价的 `reliableCall()` 又会隐藏风险。

| 层 | 负责的状态 | 接口例子 |
| --- | --- | --- |
| Business API / IDL | 方法、字段、业务结果与幂等 scope | reserve、queryOrder、subscribeQuotes |
| Runtime | pending、deadline、generation、cursor | submit、poll、expire、resume |
| Transport adapter | buffer、连接、publication、delivery 状态 | trySend、onDelivery、close |
| Control plane | registry revision、route、ACL、readiness | resolve、watch、publishReady |

可显式声明能力：ordered scope、maxPayload、replay availability、persistent acceptance、cancellation semantics。比如 SPSC adapter 本身没有跨进程持久历史；Solace Guaranteed ACK 也不代表业务 apply。调用方应能看到最终结果的含义，避免“切个 adapter 就获得同样可靠性”的假设。

### 26.2 Registry 的最小记录与失效条件

服务记录可包含 serviceId、instanceId、incarnation、endpoint/transport、schema capabilities、owner/shard、authority epoch、health、business readiness 和 registry revision。租约/TTL 帮助清理失联记录，但不能单凭过期撤销进程的外部执行权。

Client 缓存解析结果，watch 更新在控制线程验证并构建新 immutable route table，数据面在安全点切换版本。旧实例恢复后必须以新 incarnation 注册；旧 watch callback 不能把客户端路由回过时 owner。Watch 丢失 revision 或服务端历史压缩后执行全量 resync。

若 registry 不可用，已有连接是否继续应由合约决定：可独立运行的定价可继续到 freshness/lease 上限；不能确认 authority 的交易写操作应按安全策略停用。Registry HA 与订单状态机 HA 不是同一件事。

### 26.3 gRPC resolver 如何接入自研发现

Resolver 将逻辑服务名变成 endpoint 和 service config；load balancer 再选择调用目标。对于无状态管理查询，可使用合适的分流策略；对于 account-sharded 风险服务，应按权威 owner 路由，不能随机轮询到未拥有该状态的实例。

Health serving 说明 transport/service 自报健康，不能证明该实例已经 replay 完、安装最新风险配置或有权限执行。应用需要单独的 business readiness，以及明确的 NOT_READY/STALE_VERSION/WRONG_OWNER 响应。Resolver 和 xDS 能承担发现机制的一部分，完整注册和治理仍由部署的控制系统提供。[G2][G3]

### 26.4 订阅必须有状态机

订阅建立至少经历 REQUESTED、ROUTE_INSTALLED、SYNCHRONIZING、LIVE；失败可进入 RECOVERING/FAILED；取消进入 CANCELLING/CLOSED。网络连接成功或 broker 已安装 topic interest，不足以说明 subscriber 的初始业务状态完整。

[FIGURE:subscription]

若数据是完整 latest-state，LIVE 可定义为初始 key 集合完整、删除语义已应用且后续版本连续；若是 order book delta，必须有一致 snapshot cut 和相应后缀。Readiness 是订阅 contract，不能靠“等 100ms 应该好了”实现。

### 26.5 Snapshot + live 的无缺口建立协议

一种实现选择是先安装 live interest 并有界缓存，再取得权威 snapshot@V；丢弃/核验缓存中 <=V 的重复，只按顺序应用 >V 的后缀，达到已知连续前沿后发布 LIVE。关键前提是 snapshot 供应方能保证 cut 与流对应，并且窗口不足时有 replay/resnapshot。

另一种选择是服务端将 snapshot 边界和后续 delta 放在同一有序 session。无论哪种，必须识别 subscription generation、source epoch、snapshotId、cut 和 delta identity。不能把不同 instance 的 snapshot 与旧 epoch 的增量混合。

| 场景 | 正确动作 |
| --- | --- |
| snapshot 中缺少某 key | 按合约区分不存在、未返回与删除 |
| 缓存溢出 | 明确重建或从日志补齐 |
| source 重启 | 校验新 epoch，重新同步 |
| live 与 replay 重叠 | 同一 identity 去重并检查冲突 |
| 缺少中间 delta | 保持 NOT_READY，恢复缺口 |

### 26.6 Unsubscribe 的四个完成边界

可以分别定义：客户端不再接受新回调、broker route 已移除、队列中旧数据已 drain、业务资源可以回收。调用 `unsubscribe()` 返回必须说明对应哪一个边界。仅从 map 删除 subscription 对象，I/O callback 仍可能带着旧指针到达。

常见实现用 subscriptionId + generation。旧 generation 的数据不能污染新订阅，但仍需要安全销毁旧 callback 及 buffer。若客户要求“完成后绝不再收到回调”，需要 callback fence 和在途回调计数；若只是“不再承诺新数据”，可允许 drain 但要明确语义。

取消与重订阅同一 instrument 时，generation 也避免把旧 snapshot completion 误用为新 LIVE。Generation 只识别旧工作，不自动处理它持有的内存和资源。

### 26.7 轻量异步 RPC Runtime

Transport header 至少能识别 method/schema、request identity、attempt/session scope、source incarnation、payload length 和 deadline budget。业务 RequestId 重试保持稳定；slot token 随本地复用增加 generation；二者不能互换。

Pending table 用固定容量 slots + free list + ID 索引；deadline 使用 indexed heap 或有界 timing wheel。完成路径先可靠记录业务结果，再释放 slot；超时路径先把 Unknown 交给可恢复核对流程，再回收易失资源。迟到响应不修改已复用 slot，但可能是旧业务已成功的证据。

```cpp
// Conceptual single-owner dispatch. Persistence is abstract.
void onReply(Token token, RequestId id, const Result& result) {
    auto* pending = findActive(token, id);
    if (!pending) {
        enqueueLateResultForReconciliation(id, result);
        return;
    }
    if (!persistBusinessOutcome(id, result)) return;
    notifyOnce(*pending, result);
    releaseSlot(token);
}
```

这段伪代码中的 persist/notify 不具有天然跨系统原子性。若通知也要求 crash 后继续，通知应来自可恢复 outbox。不能因内存回调执行一次就声称外部结果 exactly-once。

### 26.8 Deadline budget、时钟与取消

本机 timeout 用 monotonic clock；不同主机的 absolute monotonic timestamp 无法直接比较。跨机可传剩余 budget，并按协议扣除已耗时间；如传 wall-clock expiry，则需明确定义时钟误差和保守策略。gRPC 的 deadline propagation 也围绕剩余时间处理，具体语言需确认配置。[G7]

Client cancel 表示不再等待，不证明远端没有执行。若业务要真正撤销，应定义独立 CancelRequest 与原操作竞争的权威状态转换，并返回 Cancelled/TooLate/Unknown。已经成交的订单不能靠取消 RPC 回调撤销。

### 26.9 面试与 OA

问：Registry watch 更新了 owner，为什么旧实例仍可能发单？答：发现影响未来路由，不撤销旧 socket 和 pending 工作；需真实执行边界 fencing。

问：subscription ACK 到了为什么仍不能交易？答：route ready 不证明 snapshot、增量后缀、版本和 freshness 已齐备。

笔试：32 个 slot、平均 RTT 200µs，忽略其他瓶颈时吞吐上界约 160k/s。目标 100k/s 时平均在途约 20；余下 12 个不是 p99.9 或突发容量证明。若 1% 请求进入平均 2s 的 Unknown 核对，平均还需约 2000 个独立 unknown record，不能藏在 32 个 transport slot 中。

OA：实现 subscribe/snapshot/delta/unsubscribe 状态机，输入可乱序、重复和跨 generation。输出 LIVE 只能在 cut 和连续后缀完整时产生；测试旧 snapshot 迟到、缓存满、source epoch 切换和 unsubscribe 后 callback fence。

## 27 | LP 案例：Last Look Streaming 与权威成交边界

设计问题：移除逐笔查询的 RTT 后，怎样保证本地判断使用有效状态，并在客户超时、数据库提交和风险预占之间恢复正确结果？

### 27.1 已知场景和分析假设

已有描述：Gateway 原来逐笔 RPC 查询 Pricing Engine 的相关数据；后来 Pricing Engine streaming 数据，Gateway 在本地查询。另一个业务描述是 Gateway 转给 Trade Capture，后者提交 DB，再返回客户业务结果。以下是这两个场景的架构分析，不代表已经审计实际实现。

分析假设：streaming 数据足以支持约定的 Last Look 判断；成交权威是可靠的 Trade Capture 事务；在它之前没有另一个已经成立的不可逆客户成交。若实际规则、协议或外部执行不同，应重新确定权威边界。

### 27.2 为什么本地查询可以改变延迟下界

逐笔查询的关键路径包含排队、发送、远端调度、查询和返回。改为 streaming 后，该查询可变为本地读取，但成本转移到状态复制、版本、freshness 和恢复。Async RPC 可以重叠请求，却不消除一笔依赖远端回复的因果往返。

[FIGURE:lastlook]

示例仅作计算：若一次必要 RPC 的端到端成本 120µs，本地读与校验 1µs，理想上可移除约 119µs 的该部分路径。这不是本系统实测，也不代表总延迟等量下降；其他排队和新 freshness 检查仍存在。

### 27.3 本地 QuoteState 的最小合约

| 字段/状态 | 作用 |
| --- | --- |
| instrument、side、price/size | 区分判断对象 |
| pricing incarnation/sourceEpoch | 区分重启前后的版本域 |
| quoteVersion、source sequence | 防止旧状态覆盖新状态 |
| config/model identity | 确认规则和模型匹配 |
| source time、receive time | 区分生成时效与传输停顿 |
| validUntil/TTL、tradable flag | 明确有效期和撤销 |
| snapshot cut、live readiness | 防止使用半初始化状态 |

Receive time 很新不证明数据生成时间很新：replay 或上游积压也会刚刚到达。跨机 source time 判断需要时钟误差模型；本地 monotonic receive age 可检测接收停顿，但单独不能证明 source freshness。

### 27.4 状态变快后仍然存在的竞态

Gateway 读取 version100 后，Pricing 推送 version101；订单按100还是101判断，由业务 contract 决定。可以使用客户 quote identity、判断时刻的 latest valid state，或另一个约定参考点。应记录实际使用的 quote/config version，才能解释历史 accept/reject。

如果 Gateway 有多个线程，不应让 price、size、valid flag 来自不同版本。Single writer + immutable snapshot/版本校验是候选实现。普通 seqlock 不能通过事后重读序号来合法化 C++ 非原子数据竞争；实现必须遵守语言内存模型。

### 27.5 Streaming 不能取代共享额度的 check-and-reserve

Pricing 数据可在本地复制，不代表所有决策都变成只读。两 Gateway 都看见 available100，各自接80，合计160。共享 credit 的承诺仍需权威原子预占、安全 quota 或等价事务机制。

若将 quota100 分成 A60/B40，A 无需逐单跨机协调但最多占用60；B 的闲置40不能直接被 A 使用。额度迁移必须防旧 owner pause/restart 后重复使用。非线性 portfolio 风险也不能直接按 nominal qty 分额度。

### 27.6 单个 DB commit 可以成为客户成交权威

若 Trade Capture 在同一事务中写 trade/order、稳定请求身份和必要结果，可靠提交成功后再回复客户，该事务可成为操作的线性化点，前提是隔离、唯一性和读取规则符合要求。Gateway 的可靠性可围绕结果恢复设计，中间消息不必每一跳都另建共识。

[FIGURE:commit]

订单身份例子是 client identity + business scope + ClOrdID，实际 uniqueness scope 必须按双方协议确定。同 ID 不同参数应冲突；重复提交应查询并返回原结果。若 DB 有只读副本，关键结果查询要满足所需一致性，不能读到落后结果就断言不存在。

### 27.7 四种崩溃窗口

| 发生位置 | 客户看到 | 恢复原则 |
| --- | --- | --- |
| 到达后、事务前 | timeout/断连 | 原请求可能仍在途；同 ID 查询/重试 |
| DB commit 过程中 | unknown | 按事务身份核实真实结果 |
| commit 后、回复前 | timeout | 返回已提交原结果 |
| FIX 回复丢失 | 无最终报告 | session recovery 与业务查询配合 |

FIX ResendRequest 保护 session message 恢复；OrderStatusRequest 查询应用订单状态。二者不能互相完全替代，也不保证查询结果含有完整历史成交明细。具体可用消息、字段与双方恢复规则由 FIX profile 决定。[F1]

### 27.8 Not Found 和 late commit 的竞争

客户端 timeout 后马上查状态，得到 Not Found，原请求却还在数据库队列。若客户端据此新建另一个订单，可能后来两笔都成交。终止原请求需要权威机制：在同一业务身份上提交拒绝 tombstone，或事务执行时检查有效期；不能只设置客户端本地计时器。

Status API 最好明确 Pending、Committed、Rejected、Unknown 和 DefinitivelyNotExecuted，并返回 authority/version 信息。将所有非成功都压成 bool false，会诱导调用方错误释放风险或重复提交。

### 27.9 风险、hedging 与 outbox 的独立恢复

客户成交 DB 只有一个 commit，不代表风险服务和 hedge venue 都在这个事务里。Reserve 成功、trade DB 失败会留下 orphan；trade DB 成功、risk commit RPC 丢失则可能仍显示 pending reserve。Unknown 期间需要保守计量和核对。

一种选择是在 trade DB transaction 中写 outbox，由可靠 dispatcher 驱动风险转换和下游 booking。Dispatcher 仍可能重复投递，接收方必须幂等。Hedge 若已在外部执行，即使 DB 事务回滚也不能抹去外部事实；需独立 intent、venue identity 和 reconciliation。

### 27.10 失效策略和验收

当 quote stale、epoch 切换或 snapshot 不完整时，动作可以是拒绝、暂停相关 instrument、重新同步，或在业务允许时回退查询。回退 RPC 会重新引入 RTT 与容量需求，不能在所有 gateway 同时失效时无界放大 Pricing 负载。

验收至少注入：pricing pause、live gap、旧 epoch 迟到、config 不匹配、Gateway 在读版本后暂停、Trade Capture commit 后丢回复、Not Found 后 late commit，以及 risk accepted 迟到。检查客户结果唯一、风险不超额、历史可解释和恢复时间；这比只测本地 lookup 纳秒数更接近完整改造效果。

### 27.11 面试与 OA

问：这次优化的核心是什么？答：把可复制的只读信息从逐请求依赖变为提前分发，同时显式保证本地状态有效；共享权威变更仍需原子决定。

问：何时无需把 Gateway 全部放进 Aeron Cluster？答：如果另一可靠事务边界已经保护权威成交，Gateway 可使用轻量 HA、稳定身份和业务结果恢复；它仍需保护 session、风险和执行权限。

OA：实现版本化 QuoteCache 和 OrderOutcome 状态机。QuoteCache 拒绝旧 epoch/旧 version、处理撤销和过期；OrderOutcome 保持 Unknown，直到获得权威提交/终止证据。测试 timeout 后 Not Found，再 late commit；最终不得产生第二笔业务或提前释放必要风险。

## 28 | Kafka、Archive、Cluster 的选型与运行手册

设计问题：从要恢复的对象和失败模型出发，比较三个经常被放在一起讨论的日志系统。

### 28.1 三种核心对象

| 维度 | Kafka | Aeron Archive | Aeron Cluster |
| --- | --- | --- | --- |
| 核心对象 | 分布式 partition log | 一个个录制的 stream | 共同权威的 cluster log + RSM |
| 正常消费 | consumer fetch/poll | live transport 或 replay | service 处理 committed prefix |
| 恢复坐标 | topic/partition + offset | recording lineage + byte position | leadership/log lineage + position |
| 分发 | group 独立消费 | subscription/replay 由应用安排 | ingress/egress + 应用分发 |
| 复制 | partition replicas/ISR | recording replication | quorum + election + committed history |
| 应用状态 | 应用/框架管理 | 应用管理 | deterministic service + snapshot |
| 外部副作用 | 应用幂等/对账 | 应用幂等/对账 | 仍需 fenced executor/对账 |

Archive 不是简化 Kafka consumer group；Cluster 也不是给所有 Archive recording 自动加 leader election。它们可以组合，但要定义数据身份、提交映射和各自权威范围。[K1][A2][A4]

### 28.2 先列故障，再解释 ACK

| 故障 | 需要的证据 | 常见误判 |
| --- | --- | --- |
| process crash | 其他进程/存储上的可恢复历史 | 内存里已经 enqueue |
| host/disk loss | 独立故障域的数据副本和 promotion 规则 | 同盘两个文件 |
| all-host power loss | 符合协议的持久同步及设备保证 | 多副本 ACK 自动等于 fsync |
| network partition | 唯一 authority、合法 quorum 或安全仲裁 | 心跳超时即旧主已死 |
| corrupted state | 可验证日志/快照、独立恢复点 | replica hash 一致即代码正确 |
| external unknown | 稳定 ID、查询、session recovery | timeout 等于失败 |

RPO 应按已确认业务和故障范围陈述；RTO 应按安全恢复服务的完整关键路径测量。Product name、replication factor 和 offer success 都不是完整 SLA。

### 28.3 典型选择路径

只需保存高速 raw ticks 并定位 replay，可评估 Archive；需要大量独立 consumer、保留历史、企业数据生态，可评估 Kafka；需要对非交换状态转换共同提交并安全切 leader，可评估 Cluster 或等价可靠事务系统。

若已有权威 DB，先检查它是否满足事务、durability 和 HA，再决定是否还需要额外共识。若只需要可重建 indicative pricing，完整 RSM 可能增加不必要的排序和复制成本。以上是候选方案，置信度中：负载、团队维护能力和现有平台可能改变结论。

### 28.4 落后诊断按前沿逐段定位

| 观察 | 首先核实 | 后续检查 |
| --- | --- | --- |
| Aeron pub-pos 增长、snd-pos 停 | 是否同一 publication | sender duty cycle、window、NIC |
| rcv-hwm 高、rcv-pos 停 | image/session/采样匹配 | gap、NAK、重传、接收调度 |
| rcv-pos 增长、sub-pos 落后 | consumer 处理预算 | 长 callback、业务依赖、队列 |
| recording lag 增长 | recorder 与 live 前沿映射 | I/O、sync、CPU、磁盘余量 |
| commit 落后 append | term/lineage/必要副本 | quorum、slow replica、存储 |
| Kafka consumer lag 增长 | offset 边界及 group assignment | poll、处理、rebalance、事务 LSO |

差值是定位线索，不是单一因果证明。Clock、采样和 coordinate 不同会制造假象。排查先保留原始指标、错误和版本，再改变配置，避免一次调多个参数使原因不可解释。

### 28.5 变更上线前的可审查结果

保存 server/client 版本、schema/config hash、测量边界、参数和故障模型。正常负载验证后，演练 slow reader、disk stall、leader pause/resume、response loss、snapshot/replay 和回滚。回滚也需兼容旧 schema、日志和 snapshot，不是只把旧 binary 启动回来。

当性能与可靠性目标冲突，应明确调整哪一个约束。例如跨地域 RPO0 会进入远端 RTT；异步复制降低正常延迟却增加受影响故障窗口；独立 quota 避免逐单全局协调却降低额度利用率。设计评审的价值在于让这些选择可见。

### 28.6 贯穿全书的口述题

“一个成功 ACK 到底承诺了什么？”先给 business identity、authority、commit boundary 和 failure model，再解释重试/未知结果、恢复坐标和执行权。最后给出能证伪该承诺的故障实验。能完整回答这一题，才有基础讨论某种 middleware 是否适合具体交易链路。


## 附录 A | HFT Middleware 快速选型与面试索引

### A.1 技术矩阵

| Technology | Ordering scope | Replay / durability | HA boundary |
| --- | --- | --- | --- |
| SPSC | 单 link | 无（默认） | 进程内 |
| Disruptor | ring sequence | 有限窗口 | 进程内 |
| ZeroMQ / NNG | peer/pattern | 应用自建 | reconnect，非consensus |
| Aeron Transport | image/session position | 有限 transport repair | 传输冗余 |
| Aeron Archive | recording position | recording / replay，sync可配置 | recording replication |
| Aeron Cluster | 权威 cluster log | snapshot + replay | consensus / RSM |
| Chronicle Queue | queue index | mapped persistent log | 复制另行配置 |
| Kafka | partition offset | retention /transaction | partition ISR +metadata quorum |
| Solace | endpoint / flow | Guaranteed、可配置replay | broker HA |
| NATS JetStream | stream sequence | retained stream / ACK | replicated stream |
| RabbitMQ | queue / stream | queue redelivery /stream | quorum queue |
| Redis Streams | stream ID | retention +persistence | replication / failover |

### A.2 高频面试问题与回答抓手

| 问题 | 重点 | 回顾 |
| --- | --- | --- |
| TCP 可靠为什么还要 replay？ | connection bytes vs session/business history | 05, 18 |
| Publish success 是否不丢消息？ | accepted、recorded、durable、commit | 01, 07, 20 |
| 如何处理慢 consumer？ | queue age、bounded capacity、journal-backed cursor | 04, 08 |
| Aeron 三层差异？ | transport / archive /consensus | 07-10 |
| Kafka acks=all 是否 quorum？ | ISR + min ISR，非 Raft commit rule | 13, 22 |
| SBE vs Protobuf？ | fixed offsets vs tag/varint，真实schema | 16-17 |
| 两路 feed 如何去重？ | scoped seq，first valid arrival，gap repair | 18 |
| PTP 能代替 sequencer？ | 时间戳≠权威执行顺序 | 19 |
| 多 pipeline 如何避免 barrier？ | 依赖 watermark + versioned state | 19, 24 |
| write 成功意味着 durable？ | page cache / sync / failure domain | 20 |
| Snapshot 与 journal 如何一致？ | actual cut + cursor + in-flight state | 21 |
| 如何从 replay 切换 live？ | lineage、连续前缀、overlap dedup | 09, 21 |
| 如何防双 primary 下单？ | consensus + external fencing | 22 |
| ACK lost 是否重发？ | stable identity + unknown outcome | 23 |
| 如何避免重复 reserve？ | atomic effect + dedup + result | 23 |
| 如何验证15µs SLA？ | open-loop、end-to-end p99.9、fault modes | 24 |

### A.3 系统设计回答模板

先定义业务及失败范围：延迟测量端点、消息大小、持续/burst rate、fan-out、RPO/RTO、不可变业务约束；再画 data plane 和 authority plane，明确状态 owner、ordering domain、commit、版本、内存生命周期。逐段解释过载、重试、crash window、snapshot/replay、leadership/fencing 与外部核对。

最后给出性能实验和故障注入矩阵，说明假设与未知项，不把产品宣传或理论上限当实测。

### A.4 复习路线与实战题

| 项目 | 重点设计 | 最小验收 |
| --- | --- | --- |
| P1 Market Data Platform | A/B arbitration、L3→L2、gap/snapshot | 双路缺包后正确重建，top N 一致 |
| P2 HA Sequencer & Journal | N×SPSC、commit、durable log、replay | crash 前后权威 prefix 一致 |
| P3 Multi-dimensional Risk | async_run、D1→D2、version join、reservation | 无全局 barrier，双订单不超额 |
| P4 OMS & Gateway | FIX/FIXP session、order lifecycle、fence | ACK lost、failover 不盲目重复发单 |

建议面试准备先讲明不变量，再描述数据路径。对每一个组件说明正常路径、超载路径、恢复路径和权限边界。特别练习解释为什么已有TCP/Aeron/Kafka 的可靠机制仍需要业务 journal、dedup 和reconciliation。


## 附录 B | 公式、工程验收与参考资料

### B.1 公式速查（简化模型）

| Formula | 成立条件 / 意义 |
| --- | --- |
| L = λW | 稳定系统平均在途量 |
| backlog = max(0,λ-μ) × t | 恒定 burst、初始空队列 |
| T_catchup = B/(μ-λ) | μ>λ，持续实时流 |
| BDP = rate × feedback RTT | 反馈窗口的粗估 |
| cycles/event ≈ frequency / throughput | 单核、测量口径一致 |
| C_avg = C_e + C_f/B | 固定成本 batch 摊薄 |
| Ready =min(W_inputs,W_deps,W_commit) | 相同 lineage、完整前缀、状态可用 |
| Q = floor(N/2)+1 | 固定等权多数派 |
| T_parallel ≈ seq +max(commit,compute) +output | 两者可独立并行，非分位数相加 |
| bytes/day = rate × record size ×seconds | 不含压缩、写放大与备份 |

### B.2 验收矩阵

| 实验 | 必须检查 |
| --- | --- |
| Open-loop rate sweep | p50/p99/p99.9，拒绝、超时、drop，实际吞吐 |
| Burst / slow subscriber | oldest-event age，queue capacity，关键路径隔离 |
| Cross-NUMA / SMT | coherence、LLC/TLB miss、CPU utilization |
| Partial fan-out | 已成功目标不重复，未完成目标可恢复 |
| Replay / live overlap | committed prefix 完整，无重复应用 |
| Snapshot during load | capture pause，COW memory，manifest 一致 |
| Process crash / power loss | 区分 kernel page cache 与持久化故障 |
| Partition / old leader resume | 不出现新非法 commit 或旧执行权 |
| ACK loss / fill-cancel race | 稳定业务 ID，正确 risk reservation |
| DR drill | site-level RPO/RTO，配置、密钥、session 恢复 |

### B.3 资料、版本范围与验证边界

参考核对日期：2026-12-15。Kafka 的机制说明主要采用固定的 4.0 文档，避免把随时间改变的默认值写成永久事实；这不是“当前最新版本”的声明。Aeron、Solace、gRPC 等在线文档和 master 源码会更新，部署前应固定具体 release、配置和 API。

原理与协议推导置信度高；具体平台选型置信度中，因为没有本项目硬件、生产配置和端到端故障测试结果。正文中的数字除明确说明外均为算例，不是产品实测。框架、LP 和 HA 章节包含设计选择与分析假设，不代表对生产系统的审计。

本次重新编译并运行仓库已有 C++20 OA 参考程序的基础断言。正文伪代码、gRPC 示例、网络与持久化协议未据此获得生产验证；它们需要各自的依赖、集成与故障实验。参考入口支持进一步核对，不能代替交易所的具体版本及双边协议。

### B.4 官方文档与原始资料

| 标识 | 资料 | 本文使用范围 |
| --- | --- | --- |
| K1 | [Apache Kafka 4.0 Design](https://kafka.apache.org/40/design/design/) | 分区日志、replication、语义与 compaction |
| K2 | [Kafka 4.0 Topic Configs](https://kafka.apache.org/40/configuration/topic-level-configs/) | retention、min ISR 等配置范围 |
| K3 | [Kafka 4.0 Producer Configs](https://kafka.apache.org/40/configuration/producer-configs/) | acks、batch、idempotence、retry |
| K4 | [Kafka 4.0 Consumer Configs](https://kafka.apache.org/40/configuration/consumer-configs/) | fetch、poll、offset、group |
| K5 | [Kafka 4.0 Hardware and OS](https://kafka.apache.org/40/operations/hardware-and-os/) | flush、OS cache 和持久化假设 |
| K6 | [Kafka Transactions Design](https://kafka.apache.org/40/design/design/#using-transactions) | Kafka 内的读-处理-写边界 |
| A1 | [Aeron Publications & Subscriptions](https://aeron.io/docs/aeron/publications-subscriptions/) | offer、poll、claim 与生命周期 |
| A2 | [Aeron Archive Overview](https://aeron.io/docs/aeron-archive/overview/) | recording、replay、replication |
| A3 | [Aeron Archive Wiki](https://github.com/aeron-io/aeron/wiki/Aeron-Archive) | sync level、catalog、录制配置 |
| A4 | [Aeron Cluster README](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/README.md) | replicated log 与 service 模型 |
| A5 | [Aeron Cluster Timers](https://aeron.io/docs/aeron-cluster/cluster-timers/) | deadline timer、snapshot、replay |
| A6 | [Aeron Efficient Business Logic](https://aeron.io/docs/aeron-cluster/efficient-business-logic/) | 确定性、外部任务与分片 |
| Q1 | [Raft Extended Paper](https://raft.github.io/raft.pdf) | 选举、复制、安全性、成员变更 |
| S1 | [Solace Request Reply Messaging](https://docs.solace.com/API/API-Developer-Guide/Request-Reply-Messaging.htm) | ReplyTo、CorrelationID 和应用责任 |
| S2 | [Solace Core Messaging API Concepts](https://docs.solace.com/API/API-Developer-Guide/Core-Messaging-API-Concepts.htm) | Pub/Sub 与请求响应基础能力 |
| S3 | [Solace Message Delivery Modes](https://docs.solace.com/Get-Started/message-delivery-modes.htm) | Direct / Guaranteed |
| S4 | [Solace Message Replay](https://docs.solace.com/Features/Replay/Message-Replay-Overview.htm) | 独立 replay log 的能力范围 |
| S5 | [Solace Dynamic Message Routing](https://docs.solace.com/Get-Started/dynamic-message-routing.htm) | broker 间订阅兴趣和消息传播 |
| G1 | [gRPC Core Concepts](https://grpc.io/docs/what-is-grpc/core-concepts/) | service、RPC 和 streaming |
| G2 | [gRPC Custom Name Resolution](https://grpc.io/docs/guides/custom-name-resolution/) | DNS、自定义 resolver、xDS |
| G3 | [gRPC Service Config](https://grpc.io/docs/guides/service-config/) | 负载均衡、方法行为与健康检查 |
| G4 | [gRPC Retry](https://grpc.io/docs/guides/retry/) | 透明重试、policy、runtime commit |
| G5 | [gRPC C++ Best Practices](https://grpc.io/docs/languages/cpp/best_practices/) | API、回调、生命周期 |
| G6 | [gRPC Performance Best Practices](https://grpc.io/docs/guides/performance/) | channel 复用、streaming 与排队 |
| G7 | [gRPC Deadlines](https://grpc.io/docs/guides/deadlines/) | 期限、取消与传播 |
| Z1 | [libzmq Socket API](https://libzmq.readthedocs.io/en/latest/zmq_socket.html) | pattern、HWM 和线程约束 |
| C1 | [Chronicle Queue Source](https://github.com/OpenHFT/Chronicle-Queue) | mapped log、appender、tailer |
| N1 | [Core NATS](https://docs.nats.io/learn/core-nats/) | Core Pub/Sub 与 request/reply |
| N2 | [NATS JetStream](https://docs.nats.io/concepts/jetstream) | stream、consumer、ACK 与保留 |
| R1 | [RabbitMQ Confirms and Acknowledgements](https://www.rabbitmq.com/docs/confirms) | publisher/consumer 的独立确认 |
| R2 | [Redis Streams](https://redis.io/docs/latest/develop/data-types/streams/) | PEL、XACK、claim 与保留 |
| R3 | [Redis WAIT](https://redis.io/docs/latest/commands/wait/) | 副本确认与一致性限制 |
| E1 | [SBE Wiki](https://github.com/aeron-io/simple-binary-encoding/wiki) | 编码、schema 与生成器 |
| E2 | [Protobuf Encoding](https://protobuf.dev/programming-guides/encoding/) | wire format、字段与数值编码 |
| E3 | [FlatBuffers Internals](https://flatbuffers.dev/internals/) | vtable、offset 与布局 |
| E4 | [Cap'n Proto Encoding](https://capnproto.org/encoding) | word、segment、pointer |
| F1 | [FIX Trading Community Standards](https://www.fixtrading.org/standards/) | 标准入口，具体业务依 profile |
| F2 | [Nasdaq Trading Specifications](https://www.nasdaqtrader.com/Trader.aspx?id=TradingSpecs) | ITCH/OUCH/session 规格入口 |
| L1 | [linux-rdma ibv_post_send](https://github.com/linux-rdma/rdma-core/blob/master/libibverbs/man/ibv_post_send.3) | WR、completion 与 buffer 生命周期 |
| L2 | [Linux write(2)](https://man7.org/linux/man-pages/man2/write.2.html) | short write、错误与持久化边界 |
| L3 | [Linux fsync(2)](https://man7.org/linux/man-pages/man2/fsync.2.html) | data、metadata、目录同步 |
| L4 | [Linux bind(2)](https://man7.org/linux/man-pages/man2/bind.2.html) | 本地地址绑定与错误 |

### B.5 进一步阅读

[CME Client Systems Wiki](https://cmegroupclientsite.atlassian.net/wiki/)、[Chandy-Lamport Snapshot Paper](https://lamport.azurewebsites.net/pubs/chandy.pdf)、[LMAX Disruptor](https://lmax-exchange.github.io/disruptor/)、[PostgreSQL WAL Reliability](https://www.postgresql.org/docs/current/wal-reliability.html)、[HdrHistogram C](https://github.com/HdrHistogram/HdrHistogram_c)、[NNG](https://nng.nanomsg.org/)。其中交易所规则、商业能力和产品默认值需依选定版本再次核实。


## 附录 C | C++20 OA 参考实现与测试

本附录保留六组 OA 的目标与复杂度，代码直接取自仓库维护的 HFT_Middleware_OA_Reference.cpp。执行基础断言验证；不包含真实网络、存储、共识或生产性能保证。所有代码段组合时使用下列共享 include/type。

```cpp
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <optional>
#include <map>
#include <unordered_map>
#include <vector>
#include <span>
#include <thread>
#include <utility>
#include <limits>
using U = std::uint64_t;
using I = std::int64_t;
```

### C.1 Bounded SPSC

push/pop O(1)，空间 O(N)。双向 release/acquire 保护数据发布和 slot 复用。测试空/满、环绕、双线程顺序。

```cpp
// SPSC only; trivially copyable integer payload.
template<std::size_t N>
class Spsc {
    static_assert(N > 0 && (N & (N-1)) == 0);
    std::array<U,N> slots{};
    alignas(64) std::atomic<U> w{0};
    alignas(64) std::atomic<U> r{0};
public:
    bool push(U x) noexcept {
        U p = w.load(std::memory_order_relaxed);
        if (p-r.load(std::memory_order_acquire)==N)
            return false;
        slots[p & (N-1)] = x;
        w.store(p+1,std::memory_order_release);
        return true;
    }
    bool pop(U& x) noexcept {
        U p = r.load(std::memory_order_relaxed);
        if (p==w.load(std::memory_order_acquire))
            return false;
        x = slots[p & (N-1)];
        r.store(p+1,std::memory_order_release);
        return true;
    }
};
```

### C.2 A/B Feed 与乱序去重

同一已验证 epoch 的连续序号；有界窗口，缺口不能跳过。单次插入 O(1)，drain 均摊 O(1)。

```cpp
// Same validated epoch. Sequences start at 1, no wrap.
template<std::size_t W>
class Reorder {
    static_assert(W > 0 && (W & (W-1)) == 0);
    struct Event { U seq, value; };
    std::array<std::optional<Event>,W> slots{};
    U applied = 0;
public:
    enum class Result { Buffered, Duplicate, Conflict, GapTooLarge };
    Result insert(U seq,U value) {
        if (seq<=applied) return Result::Duplicate;
        if (seq-applied>W) return Result::GapTooLarge;
        auto& s=slots[seq & (W-1)];
        if (s) return s->seq==seq && s->value==value
            ? Result::Duplicate : Result::Conflict;
        s=Event{seq,value};
        return Result::Buffered;
    }
    template<class Apply>
    std::size_t drain(Apply apply,std::size_t budget) {
        std::size_t count=0;
        while (count<budget) {
            auto& s=slots[(applied+1)&(W-1)];
            if (!s || s->seq!=applied+1) break;
            if (!apply(s->seq,s->value)) break;
            s.reset(); ++applied; ++count;
        }
        return count;
    }
    U watermark() const { return applied; }
};
```

### C.3 Binary Framing / Varint

先校验边界，再读字段；uint64 varint 最多10字节，拒绝截断及溢出。扫描 O(bytes)。

```cpp
// Toy framing: u16 total length (includes itself),
// u16 template id, then payload. Little endian.
U read16(std::span<const std::uint8_t> b) {
    return U(b[0]) | (U(b[1]) << 8);
}
// Validate the whole packet before any business action.
bool validPacket(std::span<const std::uint8_t> b) {
    while (!b.empty()) {
        if (b.size()<4) return false;
        auto len=read16(b);
        if (len<4 || len>b.size()) return false;
        b=b.subspan(len);
    }
    return true;
}
template<class Handler>
bool parsePacket(std::span<const std::uint8_t> b,Handler h) {
    if (!validPacket(b)) return false;
    while (!b.empty()) {
        auto len=read16(b);
        auto id=read16(b.subspan(2));
        h(id,b.subspan(4,len-4));
        b=b.subspan(len);
    }
    return true;
}
std::optional<std::pair<U,std::size_t>>
varint(std::span<const std::uint8_t> b) {
    U v=0;
    for (std::size_t i=0;i<b.size() && i<10;++i) {
        auto x=b[i];
        if (i==9 && x>1) return std::nullopt;
        v |= U(x&0x7f) << (7*i);
        if (!(x&0x80)) return {{v,i+1}};
    }
    return std::nullopt;
}
```

### C.4 L3 到 L2 Order Book

hash order lookup 平均 O(1)，price map 更新 O(log P)，Top N 遍历 O(min(N,P))。重复和超额更新须按合约拒绝。

```cpp
// One instrument, integer ticks/quantities, single owner.
// Allocations are allowed in this baseline implementation.
class Book {
    struct Order { bool buy; I price; I qty; };
    std::unordered_map<U,Order> orders;
    std::map<I,I> bids, asks;
public:
    bool add(U id,bool buy,I price,I qty) {
        if (qty<=0 || orders.contains(id)) return false;
        auto& levels=buy?bids:asks;
        auto it=levels.find(price);
        if (it!=levels.end() &&
            qty>std::numeric_limits<I>::max()-it->second)
            return false;
        orders.emplace(id,Order{buy,price,qty});
        levels[price]+=qty;
        return true;
    }
    bool reduce(U id,I qty) { // execute or cancel
        auto it=orders.find(id);
        if (it==orders.end() || qty<=0 || qty>it->second.qty)
            return false;
        auto& o=it->second;
        auto& levels=o.buy?bids:asks;
        auto level=levels.find(o.price);
        level->second-=qty; o.qty-=qty;
        if (!level->second) levels.erase(level);
        if (!o.qty) orders.erase(it);
        return true;
    }
    bool erase(U id) {
        auto it=orders.find(id);
        return it!=orders.end() && reduce(id,it->second.qty);
    }
    std::vector<std::pair<I,I>> top(bool buy,std::size_t n) const {
        std::vector<std::pair<I,I>> out;
        if (buy) {
            for (auto it=bids.rbegin();it!=bids.rend() && out.size()<n;++it)
                out.emplace_back(*it);
        } else {
            for (auto it=asks.begin();it!=asks.end() && out.size()<n;++it)
                out.emplace_back(*it);
        }
        return out;
    }
};
```

### C.5 Version-aware Dependency Join

用不可变版本结果和 valid-through marker 保护依赖。仅是最小教学模型，缺少完整多域恢复和持久化。

```cpp
// Complete inputs 1..V; D1 results ordered and possibly sparse.
// Marker confirms all needed results <= V were received.
class Join {
    std::map<U,I> changes; // D1 state changes keyed by version
    U validThrough=0, applied=0;
    I current=0;
public:
    bool change(U version,I value) {
        if (version<=validThrough) return false;
        return changes.emplace(version,value).second;
    }
    bool marker(U v) {
        if (v<validThrough) return false;
        validThrough=v; return true;
    }
    std::optional<I> apply(U version) {
        if (version!=applied+1 || version>validThrough)
            return std::nullopt;
        if (auto it=changes.find(version);it!=changes.end()) {
            current=it->second; changes.erase(it);
        }
        applied=version;
        return current;
    }
};
```

### C.6 Idempotent Risk Reservation

同 ID 返回原结果；check-and-reserve 在单 owner 中原子执行。线性额度示例不代表完整 portfolio risk。

```cpp
// Linear nonnegative exposure model, single owner.
// Same stable request IDs over the entire retained history.
class Risk {
    struct Reservation { I original, remaining; bool accepted; };
    struct Fill { U reservation; I qty; };
    struct Cancel { U reservation; };
    I limit, exposure, reserved=0;
    std::unordered_map<U,Reservation> requests;
    std::unordered_map<U,Fill> fills;
    std::unordered_map<U,Cancel> cancels;
public:
    enum class Result { Accepted, Rejected, Duplicate, Conflict, Invalid };
    Risk(I l,I e):limit(l),exposure(e) { assert(l>=e && e>=0); }
    Result reserve(U id,I q) {
        if (q<=0) return Result::Invalid;
        if (auto it=requests.find(id);it!=requests.end()) {
            if (it->second.original!=q) return Result::Conflict;
            return it->second.accepted?Result::Accepted:Result::Rejected;
        }
        bool ok=q<=limit-exposure-reserved;
        requests.emplace(id,Reservation{q,ok?q:0,ok});
        if (ok) reserved+=q;
        return ok?Result::Accepted:Result::Rejected;
    }
    Result fill(U exec,U id,I q) {
        if (auto it=fills.find(exec);it!=fills.end())
            return it->second.reservation==id && it->second.qty==q
                ? Result::Duplicate : Result::Conflict;
        auto it=requests.find(id);
        if (it==requests.end() || q<=0 || q>it->second.remaining)
            return Result::Invalid;
        fills.emplace(exec,Fill{id,q});
        it->second.remaining-=q; reserved-=q; exposure+=q;
        return Result::Accepted;
    }
    Result cancelConfirmed(U cid,U id) {
        if (auto it=cancels.find(cid);it!=cancels.end())
            return it->second.reservation==id
                ? Result::Duplicate : Result::Conflict;
        auto it=requests.find(id);
        if (it==requests.end() || !it->second.accepted)
            return Result::Invalid;
        cancels.emplace(cid,Cancel{id});
        reserved-=it->second.remaining;
        it->second.remaining=0;
        return Result::Accepted;
    }
    std::pair<I,I> state() const { return {exposure,reserved}; }
};
```

### C.7 运行现有基础断言

```bash
g++ -std=c++20 -O2 -Wall -Wextra -Werror -pthread \
  HFT_Middleware_OA_Reference.cpp -o /tmp/hft_middleware_oa
/tmp/hft_middleware_oa
```

main 中的基础断言位于同一 .cpp 文件。它们验证教学数据结构，未验证网络/断电/磁盘故障，也未链接 gRPC。新增 RPC/订阅/LP 状态机均为设计题或伪代码。


## 附录 D | 面试复习计划与模拟题

### D.1 面试优先级（针对资深 C++ 交易基础设施）

| 优先级 | 主题 | 验收标准 |
| --- | --- | --- |
| P0 | 02、04、18、19、23、24 | 白板解释 invariants；手写SPSC、reorder、book、risk；能逐个分析 crash window。 |
| P0 | 07-10、20-22 | 画 Aeron 路径、位置关系、replay merge、Raft commit 与fencing。 |
| P1 | 01、03、05、16-17 | 讲清 memory order、网络、wire format、复杂度和兼容性。 |
| P2 | 06、11-15 | 对比产品语义，明确适用边界，不死记配置默认值。 |

### D.2 90 分钟笔试模拟

20 分钟：内存序、容量计算和复杂度。20 分钟：Aeron term/flow control、Kafka ISR/LSO。25分钟：Sequencer 与多 Pipeline 的合法 gap、snapshot cut。25 分钟：Raft 与订单 ACK 丢失、风险恢复。评分：答案是否同时说明假设、推导、不变量和故障行为。

### D.3 120 分钟 OA 模拟

任选附录 C.2 + C.4 或 C.5 + C.6。前10分钟明确接口与约束；80分钟实现与单测；20分钟处理edge cases、复杂度；最后10分钟检查越界、异常、整数溢出、重复与非法状态转换。先写可验证 baseline，再考虑 flat hash、array/bitmap、preallocation 等性能优化。

### D.4 45 分钟系统设计模拟

题目：设计多交易所行情和订单处理系统，支持百万级消息、可靠成交、实时多维度 risk、HA 与热恢复。先澄清延迟测量边界、流量分布、恢复 SLA 和外部 venue 规则。画出 ingress、sequencing、data plane、authority、journal、recovery、egress；逐一说明 ordering domain、queue full、commit gate、stable identity 与 fencing。

必答追问：单路/双路丢包怎么处理？D1 比 D2 快100个版本如何 join？如何订阅与取消？journal停顿怎么办？旧 Primary 恢复会不会重复下单？订单已发送但 ACK 丢失怎么办？最后给出 open-loop、burst 与 fault injection 测试计划。

### D.5 自评 rubric

| 维度 | 达标标准 |
| --- | --- |
| Correctness 35% | 稳定 identity、顺序域、状态所有权、原子提交、边界测试。 |
| Failure reasoning 25% | 能解释丢包、崩溃、重试、旧 primary、未知订单结果。 |
| Performance 25% | 可计算复杂度和容量；能区分吞吐、延迟、尾延迟；提出测量方法。 |
| Communication 15% | 先给结论，再给原理、取舍和成立条件。不会把假设当已证实事实。 |

上述题型、时间与权重为训练安排，不代表任何特定公司的真实 OA、题库或评分规则。
