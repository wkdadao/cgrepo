# HFT Middleware — Aeron vs Kafka vs Solace

> Transport-centric vs Log-centric vs Routing-centric Messaging. 从数据路径、订阅重合度、可靠性语义、资源隔离和运维成本解释为什么大型银行与交易系统仍然使用 Solace，以及如何组合三种 Middleware。

## 1. 核心结论

Aeron、Kafka 和 Solace 有重叠的能力，但并不是同一类问题的完全可替换方案。

| Middleware | 核心抽象 | 主要优化目标 |
| --- | --- | --- |
| Aeron Transport | Channel / Stream / Session / Position | 低延迟、高吞吐、有序消息传输 |
| Aeron Archive | Recording / Replay | 按记录位置存储和回放事件流 |
| Aeron Cluster | Replicated log / State machine | Consensus、HA、确定性服务 |
| Kafka | Topic / Partition / Offset | 可保留、可重读的分布式事件日志 |
| Solace | Event Broker / Topic / Subscription / Queue | 动态路由、选择性分发、多种消息交付模式、企业集成 |

**Aeron 优化 how to transport；Solace 优化 who should receive；Kafka 优化 how to retain and consume history。**

这是架构重点而非排他性的功能划分。Aeron 可以通过额外组件提供持久化和一致性；Kafka 也能实时传递消息；Solace 也支持可配置的 Replay。

## 2. 三种数据路径

### 2.1 Aeron: Transport-centric

~~~text
Publisher application
    -> Publication log buffer
    -> Media Driver sender
    -> UDP unicast / multicast
    -> Media Driver receiver
    -> Subscription image
    -> Subscriber application
~~~

同机器 IPC 可以直接通过共享 log buffer 通信，不需要 UDP network hop。Aeron Transport 不要求中央 message broker，但仍有本地 Media Driver、buffer 和调度成本。

Publication offer 成功只代表消息被接受到本地 publication，不代表远端已接收、处理、复制或持久化。

### 2.2 Kafka: Log-centric

~~~text
Producer
    -> Kafka partition leader
    -> append to partition log
    -> replica replication
    -> consumer fetch
    -> consumer offset / business processing
~~~

Kafka Broker 管理 partition log、replication 和 retention。不同 Consumer Group 可独立读取相同历史事件；同一传统 Consumer Group 的 partition 在稳定分配下由一个消费者负责。

消费成功和数据删除是独立的：消费或提交 offset 通常不会立即删除对应 record，retention/compaction policy 决定历史数据是否仍可读。

Kafka 的有序保证主要针对单个 partition，不自动提供整个 topic 或跨 topic 的全局顺序。Producer 的 key-based partitioning 可用于将某些业务实体的事件映射到同一 ordering domain。

### 2.3 Solace: Routing-centric

~~~text
Publisher(s)
    -> Solace Broker
       -> topic matching / permission check
       -> Direct delivery to matching online subscribers
       -> Guaranteed queue / spool where applicable
       -> dynamic routing to interested remote brokers
    -> Consumer(s)
~~~

Solace Direct **仍然经过 Broker**。Direct 表示低开销的实时交付模式，而不是 peer-to-peer / brokerless transport。

普通 Direct-to-Direct 不提供 Guaranteed Messaging 的持久化和消息级 ACK。Direct 消息也可能通过适用配置被吸收到 Guaranteed endpoint，具体行为取决于 delivery mode、subscription 和 broker 配置。

Solace 的优势不在消除 Broker hop，而在 Broker 提供的路由、策略、可靠性交付和运维能力。

## 3. Reliable Multicast：Aeron 的结构性优势

### 3.1 与 TCP 的区别

| Feature | TCP | Aeron UDP (reliable mode) |
| --- | --- | --- |
| Transport abstraction | Reliable byte stream | Ordered message stream |
| Normal feedback | ACK / window updates | Status Message / receiver window |
| Gap recovery | ACK/SACK、retransmission | NAK-based loss recovery |
| Multicast | No native TCP multicast | IP multicast supported |
| Sender state | Per connection | Shared publication with receiver feedback |
| HOL blocking | Within connection | Within ordered Image |
| Historical replay | Application implements | Aeron Archive available |

Aeron 在 UDP 上实现消息 framing、ordering、flow control 和 retransmission。正常传输仍有 Status Message、heartbeat 等反馈；不能理解为零控制开销。TCP 也可以使用累计 ACK，并非每个 packet 必须单独确认。

低丢包、可控拥塞和充分的 CPU 资源使 Aeron 的正常传输路径更有效率。丢包时仍可能等待重传，可靠模式下不能自动跳过必要的 gap。

### 3.2 True IP Multicast

~~~text
TCP unicast:
    Sender -> Receiver A
    Sender -> Receiver B
    Sender -> Receiver C

Aeron IP multicast:
    Sender -> Network multicast group
                      |-> Receiver A
                      |-> Receiver B
                      |-> Receiver C
~~~

相同消息发给 N 个消费者：

~~~text
TCP sender payload bytes/s       = rate * message_size * N
IP multicast sender payload/s    = rate * message_size
~~~

这是理想化的发送端 data payload 模型，不计 ACK/NAK、重传、headers、batch framing、网络复制和拓扑差异。

真正的 IP multicast 将重复发送的成本转移给网络复制。Aeron MDC 如果使用多个 unicast destination，则仍需针对每个目的地发送数据，不能与 IP multicast 的发送带宽优势混为一谈。

### 3.3 Slow consumer policy

| Flow control | Concept | Trade-off |
| --- | --- | --- |
| min | 受纳入控制范围的最慢 receiver 限制 | 保护必要慢消费者，但可能拖慢 publication |
| max | 按较快 receiver 的进度推进 | 优先快速路径，慢消费者可能落后至无法实时恢复 |
| tagged | 由指定 receiver group 参与 flow control | 区分关键副本和非关键消费者 |

具体策略、group membership、timeout 及 receiver window 取决于 Aeron 版本和配置。Flow control 不能代替业务 commit ACK。慢消费者超出可重传 log buffer 范围时需要 Archive 或应用恢复协议；不能假设 reliable multicast 永久保留所有事件。

## 4. Dynamic Selective Fan-out：Solace 的结构性优势

### 4.1 Topic as routing address

例如 FX 系统使用以下 Topic：

~~~text
fx/spot/EURUSD/market
fx/spot/EURUSD/client/123
fx/spot/USDJPY/market
fx/forward/EURUSD/1M
fx/swap/USDCNH/3M
fx/trade/EURUSD/client/123
~~~

消费者可使用不同粒度的 Solace subscription：

| Consumer | Topic subscription |
| --- | --- |
| EURUSD Pricing | fx/spot/EURUSD/> |
| Forward Engine | fx/forward/> |
| Risk Engine | fx/trade/> |
| Market Data Monitor | fx/spot/*/market |
| Client Gateway | fx/spot/*/client/123 |
| Analytics | fx/> |

Solace 的 '*' 匹配单层 topic level（这里使用整个 level 的通配），末尾的 '>' 匹配后续多个层级。具体匹配语义与权限配置以产品文档为准。

Topic 表达业务消息地址，Publisher 不需要枚举所有 Consumer，也不需要为每个 Topic 创建一个独立的持久化 partition。Broker 依据 subscription 选择目标 session/queue。

Topic hierarchy 和 wildcard subscription 也必须遵循 entitlement、tenant isolation 和业务权限；topic naming 本身不是安全边界。

### 4.2 Aeron 如何提供同类能力？

Aeron subscription 的基本标识是 channel / stream，接收的 Image 还有 session 等身份。它不原生按业务消息字段进行 Solace 式 topic routing。

可选择：

- 全量 multicast + 本地过滤：简单，适合高度重合的订阅。
- 按 instrument group / product / shard 创建 stream 或 multicast group：减少无效流量，但增加 stream、buffer、group 管理成本。
- 自研 subscription registry + selective routing：灵活，但需要实现生命周期、动态变更、权限和故障处理。
- 对需要精确目标的业务使用 unicast/MDC：更直接，但 sender fan-out 成本随目标增加。

Aeron Archive 的 recording/replay 也不自动成为按业务 topic 过滤的消息 router。

### 4.3 Kafka Topic 与 Solace Topic 的区别

| Aspect | Kafka | Solace |
| --- | --- | --- |
| Topic abstraction | 一个由 partition 组成的 log namespace | 业务消息 routing address |
| Consumer selection | Topic / partition assignment | Topic subscription matching |
| Wildcard / regex | 匹配 topic names 的订阅方式 | 对每条消息的 topic 地址匹配 |
| Per-client logical queue | 通常用 group/offset 或额外机制 | Queue + topic subscriptions |
| Message retention | Log retention/compaction | Queue lifecycle；独立 replay log 可配置 |
| Fine-grained event filtering | 通常消费端或 stream processing 实现 | 原生 topic-based filtering |

Kafka 可以设计更细的 topic 或用 stream processing 生成派生 topic；这需要权衡 topic/partition metadata、broker resource、repartitioning 和运维成本。并不是说 Kafka 无法实现 selective distribution，而是基础抽象不同。

## 5. Multicast vs Selective Fan-out：量化模型

设：

- R：总输入 message rate。
- L：每条 payload bytes。
- N：consumer 数量。
- f_i：consumer i 需要的消息比例，按实际 message rate 而非 instrument 数量计算。
- F = sum(f_i)：每条消息的平均有效 consumer fan-out。

~~~text
Full multicast receiver aggregate = R * L * N
Selective receiver aggregate      = R * L * F

Ideal receiver traffic ratio      = F / N
Ideal reduction                   = 1 - F / N
~~~

例：R = 1M msg/s，L = 128 B，N = 100，所有 consumer 平均只需要 1% 的实际消息，假设单个 consumer 每条消息只需一份。

| Metric | Full IP multicast | Ideal selective routing |
| --- | ---: | ---: |
| Publisher original payload | 128 MB/s | 128 MB/s to broker |
| Aggregate consumer delivery | 100M msg/s | 1M msg/s |
| Aggregate consumer payload | 12.8 GB/s | 128 MB/s |
| Consumer useful payload fraction | 1% | 100% |
| Central broker forwarding | None required | Depends on matched recipients |

在此模型中，selective routing 可减少 99% 的 aggregate consumer traffic。但这不是整个网络带宽或端到端延迟减少 99%：还需要计入 broker ingress/egress、routing cost、NIC、subscription state、物理链路共享及多 broker topology。

对于全部消费者都需要相同数据的情况，f_i = 1，Solace 的选择性过滤没有减少必要消费量。Aeron IP multicast 则可省去重复的 sender data transmission。

**Reliable multicast 优化重复发送；selective fan-out 优化不必要的发送。**

### 5.1 选择的真正变量

| Workload property | Favors |
| --- | --- |
| High subscription overlap | Shared stream / multicast |
| Low overlap, sparse interests | Selective routing |
| Stable groups and bounded stream count | Partitioned multicast / precompiled routes |
| Highly dynamic client subscriptions | Broker routing or dedicated subscription control plane |
| Strict latency budget and known consumers | Direct transport / precomputed routing |
| Cross-application heterogeneous delivery | Enterprise broker |

平均重合度不能完全描述负载。还需要观察热点 instrument、subscription churn、平均 fan-out 和 p99 fan-out，以及 slow consumer 对其他业务的影响。

## 6. Delivery Semantics：不同业务需要不同保证

| Event | Typical requirement (business-dependent) |
| --- | --- |
| Latest Market Price / Quote | Freshness，允许在定义好的边界合并旧状态 |
| Order / Cancel / Amend | 不可静默丢失必要操作；明确接收及业务结果 |
| Fill / Execution | 可靠状态更新、去重及恢复 |
| Trade Booking | 可靠交付、幂等、审计、可恢复 |
| Reference Data | 初始化一致性及增量更新 |
| Monitoring | 可独立降级，不应阻塞交易 |
| Historical Analytics | 保留、独立消费、重新计算 |

### 6.1 Solace Direct vs Guaranteed

| Property | Direct-to-Direct | Guaranteed |
| --- | --- | --- |
| Broker | Yes | Yes |
| Ordinary durable queue/spool | No | Supported |
| Message-level acknowledgement | No | Supported |
| Offline consumer retention | No | Depends on provisioned endpoint and policy |
| Slow consumer | Discard possible | Spooling, flow control, limits |
| Use cases | Live prices, latency-sensitive distribution | Business processing, trade events |

Guaranteed 消息有 publisher acknowledgement 和 consumer acknowledgement 等不同边界；具体确认的存储和 HA/DR 语义以 broker 配置及产品合同为准。队列额度、TTL、discard policy、endpoint durability 等均影响保证。

Solace 可以用相同的 topic namespace 服务不同的交付需求，但 Direct/Guaranteed 的转换、非持久消息类型及 replay eligibility 需具体配置确认，不能假定所有 Direct 消息都会自动持久化。

Message Eliding 在特定 Direct delivery 配置下可降低过时更新的传输；并非通用的业务级按 StateKey conflation。应用仍需判断哪些消息可以安全覆盖。

### 6.2 Replay 与 durable log

| Component | Main role |
| --- | --- |
| Aeron Transport term buffers | Bounded live transmission and retransmission |
| Aeron Archive | Record streams and replay by position |
| Kafka partition log | Retain event history according to policy |
| Solace Guaranteed queue | Pending reliable delivery to endpoint |
| Solace Replay Log | Optional historical replay of eligible messages |

Queue 和 log 的生命周期不同：ACK 一个队列消息通常意味着可以释放该队列对消息的保留责任，而 log 可以继续保留已消费事件用于其他读取者。Kafka compaction 也不是完整历史永久保留。

Solace Replay、Aeron Archive 和 Kafka retention 都需要配置容量、保留时间及故障恢复策略，不能从产品名称推导无限历史。

## 7. Transport Reliability != Business Commit

~~~text
Local publish accepted
    -> Transport / broker accepted
    -> Remote memory received / replicated
    -> Durable under specified failure model
    -> Consumer applied
    -> Business side effect completed
~~~

这是逻辑层级示意，并非所有系统都按此串行执行。Replicated 和 durable 的顺序取决于设计；不同确认级别可能并行。

| Mechanism | What it does NOT automatically guarantee |
| --- | --- |
| TCP send() success | Peer application processed |
| Aeron offer() success | Remote received / durable |
| Solace Guaranteed publisher ACK | Downstream booking committed |
| Kafka producer ACK | External database or exchange side effect committed |
| Consumer ACK / offset commit | Exactly-once external side effect |
| RDMA completion | Remote application applied or disk durable |

Kafka 的 idempotent producer 和 transaction 可以在规定范围内提供去重与 read-process-write 的 exactly-once semantics（需要正确配置消费者和事务流程）。这不自动扩展到外部交易所、银行数据库或任意 RPC。

例如处理 Trade T：

~~~text
1. Receive T
2. Book T in external system
3. Crash before consumer acknowledgement
4. Recover and redeliver T
~~~

无论使用 Solace、Kafka 还是 Aeron Replay，都要处理重复外部操作。可使用 stable event/trade ID、idempotent sink、transactional inbox/outbox、external reconciliation 等机制，具体取决于外部系统的能力。

HA / Recovery 还需要 fencing：新 primary 接管之后，旧 owner 的写入或交易权限必须真正失效。Leader election 本身不等于 fencing。

## 8. Global Event Mesh and Enterprise Integration

大型跨地域机构可能包含多个交易中心、数百个服务以及不同语言和协议的应用。

~~~text
             London Broker
                  |
Singapore Broker -- Event Mesh -- New York Broker
                  |
              Tokyo Broker
~~~

Solace Dynamic Message Routing (DMR) 可以在适用的 event mesh 配置中传播 subscription interest，并选择性转发匹配消息。并不是所有消息都必须广播到所有地域。

可能的收益：

- Publisher 不需要知道每个 subscriber 的物理位置。
- 不必要的 WAN 数据流减少。
- 跨地域 routing、session 管理、permission、queue policy 可以由统一基础设施运营。
- 支持不同 application protocol / client ecosystem（具体 Direct/Guaranteed 等语义存在协议差异）。

仍需设计 WAN partition、跨地域 latency、route convergence、replication / DR、loop avoidance、backlog 和 capacity。Event Mesh 不意味着零额外 hop、全局有序或跨地域强一致性。

Kafka 与 Aeron 同样可以做跨地域部署，但如果目标是 Solace 式动态细粒度订阅传播，通常需要其他组件或自研 routing/control plane。

## 9. 为什么企业不直接使用 Aeron 或 Kafka 替代 Solace？

### 9.1 成本不只是单条消息延迟

企业级 Middleware 的成本至少包括：

~~~text
TCO =
    license / subscription
  + broker, storage, network and CPU infrastructure
  + application integration
  + engineering and maintenance
  + operations / support / observability
  + migration and compatibility
  + incident and availability risk
~~~

Aeron 可以避免中央 broker，却可能把 subscription management、ACL、routing、queue policy、WAN distribution 等复杂性转移到应用或自研 framework。Kafka 可以降低 durable event streaming 和 replay 的实现成本，却不是所有细粒度实时路由的自然模型。

Solace 的潜在优势是共享成熟基础设施和统一运营；缺点是额外 broker hop、broker resource contention、license/运营成本、故障影响面和供应商依赖。具体 TCO 优势需要实测及合同信息，不能普遍断言。

### 9.2 企业能力对比

| Capability | Aeron ecosystem | Kafka | Solace |
| --- | --- | --- | --- |
| Low-latency transport focus | Core | Not primary | Direct path available |
| Brokerless data transport | Yes (Transport) | No | No |
| Reliable IP multicast | Yes | No | Not primary delivery model |
| Business topic wildcard routing | Custom | Topic-name subscription; extra filtering for event content | Native topic matching |
| Consumer-specific durable queues | Custom | Log/groups; additional patterns | Native |
| Retained event streaming | Archive | Core | Configurable Replay |
| Application RSM / consensus | Cluster | Not general app RSM | Not general app RSM |
| Cross-region selective routing | Custom / additional infrastructure | Additional components | DMR |
| Authentication / authorization | Depends on component/deployment | Supported | Broker/client/topic policies |
| JMS / AMQP / MQTT integration | Adapters | Adapters | Supported protocols, configuration-dependent |
| Request/reply | Application conventions | Application conventions | Client API patterns / broker routing |

不同版本、商业发行版及 managed service 的功能会变化。这是基础产品抽象对比，不是完整 feature inventory。

Standard Chartered 等银行存在 Solace 公开客户案例；这可以说明企业级应用确实存在，但供应商案例不能证明目前所有内部系统仍使用同一拓扑，也不能独立证明性能优势。

## 10. HFT / Bank Hybrid Architecture

推荐按业务需求和 latency budget 选择不同层，而不是要求所有模块统一使用一种 middleware。

~~~text
Exchange / LP
    | FIX / TCP / UDP multicast / Onload / ef_vi
    v
Ultra-low-latency Trading Core
    Feed Handler -> Pricing -> Strategy
    OMS -> Pre-trade Risk -> Execution
    SPSC / Shared Memory / Aeron IPC & UDP
    |
    +--> Explicit authoritative event log / replication / commit
    |
    +--> Solace
    |     Client distribution
    |     Dynamic pricing subscriptions
    |     Cross-application trade processing
    |     Regional event routing
    |
    +--> Kafka
          Historical event streaming
          Surveillance / analytics
          Data platform / offline consumers
~~~

图为概念架构，不表示所有 OMS/Risk 操作都可异步，也不代表任何实际银行内部部署。

| Scenario | Candidate |
| --- | --- |
| Single-core Tick-to-Trade | Direct call / run-to-completion |
| Cross-core communication | SPSC / bounded queue |
| Cross-process low latency | Shared Memory / Aeron IPC |
| One-to-one cross-machine critical path | Onload TCP / Aeron UDP benchmark |
| Shared sequenced event distribution | Aeron reliable multicast |
| Dynamic sparse client/market subscription | Solace or precompiled selective router |
| Cross-region enterprise event distribution | Solace DMR, subject to SLA |
| Long-lived partitioned event history | Kafka |
| Replayable low-latency stream | Aeron Archive |
| Deterministic replicated service | Aeron Cluster or other RSM protocol |
| High-throughput remote memory replication | RDMA, with separate commit protocol |

不同 layer 不一定同时都需要。避免无必要的 Aeron -> Solace -> Kafka 串联 hop。通常通过明确的 async bridge / outbox 分发事件，同时定义 source of truth、event ID、ordering domain、backpressure、recovery boundary。

权威交易操作的 commit level 必须依据故障模型、业务协议和外部 side effect 设计，不能简单以选择了某个 middleware 作为正确性的证明。

## 11. 与 Multi-dimensional Async Pipeline 的关系

已有设计见：
[Multi-dimensional Dependency-driven Locally-Batched Async Pipeline](../Multi-dimensional_Dependency-driven_Locally-Batched_Async_Pipeline.md)

| Framework abstraction | Related middleware idea |
| --- | --- |
| SPSC / shared payload / channel | Aeron-like data transport |
| Cold-path Subscription Planner | Subscription registry/control plane |
| Compiled Dimension / Key Routing Table | Topic matching / selective fan-out |
| Forward Subscribe / Unsubscribe | Dynamic subscription lifecycle |
| Local demand tracking | Demand-aware computation (application-specific) |
| Natural Batching / Conflation | Batching and selective latest-state optimization |
| Async Journal / position | Recording / log |
| Version / dependency join | Business consistency (not provided by broker alone) |
| Ownership epoch / fencing | HA and migration correctness |

注意：Solace Broker 的订阅不会自动激活或停止特定应用的业务计算。我们的 Local Demand Tracking、dependency graph、D1/D2/D3 state ownership 是更高层的业务执行模型。

### 11.1 自研 fast path vs general-purpose broker

Cold Path 可以提前编译业务订阅图，计算目标 Pipeline、parallelIndex、Dimension Mask 和 Route。Hot Path 仅访问本地 Single Writer 的 compact routing table，避免每条消息进行复杂的动态 topic matching。

~~~cpp
// Conceptual example, not a complete implementation.
void on_event(const Event& ev) {
    for (const auto& route : routing_table.lookup(ev.key)) {
        publish_or_record_pending(route, ev);
    }
}
~~~

这种做法适用于同一 trading application 内业务依赖已知、延迟敏感的情况。跨应用、跨团队的开放订阅模型则可能更适合通用 broker。

Subscribe 和 Unsubscribe 沿现有业务 Pipeline 正向传播，Cold Path 反向分析依赖；需要 version/generation、初始化 snapshot、各 edge 的 drain boundary 和独立的 memory reclamation protocol。

**Aeron-like transport + Solace-like selective routing + dependency-aware execution** 是对设计思想的类比，不是对三者完整功能的等价声明。

## 12. Benchmark & Selection Checklist

不同 middleware 的测试必须对齐消息语义、硬件、拓扑、负载和测量边界。

| Dimension | Measure |
| --- | --- |
| Latency | End-to-end p50/p99/p99.9/p99.99, queue age |
| Offered load | Uniform rate, burst, peak, overload behavior |
| Fan-out | N, actual overlap, useful delivery bytes, CPU per message |
| Subscription churn | Time to first valid update, close/drain completion |
| Slow receiver | Impact on critical flow, memory/backlog |
| Reliability | Loss/retransmit, duplicates, gaps, durable/replicated lag |
| Replay | Replay speed, live catch-up, time to safe operation |
| Failure | Broker/driver/host crash, network partition, failover, fencing |
| Resources | CPU/core budget, memory, NIC, WAN, storage |
| Operations | Deployment, ACL, observability, on-call and TCO |

不要直接比较 Aeron offer() 时间、Solace publish() 返回时间与 Kafka durable producer ACK：三者的完成边界不同。

同等可靠性条件下分别测试 one-to-one、high-overlap multicast、low-overlap sparse subscriptions。使用 open-loop load 或等价方法避免 coordinated omission；统计被丢弃、合并或未交付的消息，不能仅测成功交付的样本。

没有目标硬件和生产负载的统一 benchmark，本文不提供绝对延迟排名，也不把供应商宣传的 latency/throughput 数字当作可比实验。

## 13. Interview Questions

**Q: Why do banks use Solace when Aeron and Kafka already exist?**

Aeron is optimized for low-latency message transport. Kafka is optimized for retained, partitioned event streams. Solace provides dynamic topic-based routing, selective fan-out, multiple delivery modes and enterprise event-mesh capabilities. Banks often have heterogeneous subscribers and cross-region integration requirements. A broker adds latency but can reduce application complexity and unnecessary data distribution.

**Q: What is the difference between reliable multicast and selective fan-out?**

Reliable multicast reduces duplicate transmissions of the same data to interested receivers. Selective fan-out avoids sending irrelevant data to receivers in the first place. Multicast is particularly efficient when subscription overlap is high. Selective routing is valuable when subscriptions are sparse, heterogeneous and dynamic.

**Q: Does Solace Direct bypass the broker?**

No. Direct messages still pass through the Solace broker for topic routing. Ordinary Direct delivery does not provide the persistence and message-level acknowledgement semantics of Guaranteed Messaging.

**Q: Does Aeron UDP eliminate head-of-line blocking?**

No. Reliable ordered delivery within an Image still depends on recovery of missing data. Independent streams or sessions can isolate unrelated flows, much as multiple TCP connections can isolate ordering domains.

**Q: Why not use Kafka for every trading event?**

Kafka is well suited to durable event history, independent consumers and downstream processing. Its brokered, partitioned log and consumer fetch model may not be the best fit for an ultra-low-latency hot path or dynamic message-level topic routing. The choice depends on latency budget, ordering and durability requirements.

**Q: Does a reliable middleware provide exactly-once trade execution?**

Not by itself. Transport or broker acknowledgements do not prove an external trade was booked or an exchange order was executed exactly once. Application idempotency, stable identities, recovery, reconciliation and fencing are required.

## 14. References and scope

Official documentation entry points for subsequent study:

- [Aeron Documentation](https://aeron.io/docs/) — Transport, channels, flow control, Archive, Cluster.
- [Aeron GitHub](https://github.com/aeron-io/aeron) — source and protocol implementation.
- [Apache Kafka Documentation](https://kafka.apache.org/documentation/) — topics, partitions, replication, retention, producer/consumer semantics.
- [Solace Documentation](https://docs.solace.com/) — Direct/Guaranteed messaging, topic subscriptions, queues, Message Replay, DMR, ACL and client profiles.
- [Solace Customer Stories](https://solace.com/customers/) — vendor-disclosed enterprise cases.
- Related: [Low Latency TX: DMA, PIO, CTPIO and Inline TX](Low_Latency_TX_DMA_PIO_CTPIO_and_Inline_TX.md).

本文整理此前的技术讨论；官方入口用于后续按实际版本核对细节，不是新的产品版本审计。计算示例采用均匀消息比例和理想分发模型。具体功能、ACK、replay eligibility、flow control、授权和 HA 保证以实际版本、部署及配置为准。

**Final principle: optimize transport, routing, persistence and business correctness independently; compose them according to the workload and failure model.**
