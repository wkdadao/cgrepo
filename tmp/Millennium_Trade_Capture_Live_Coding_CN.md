# Millennium 新加坡｜C++ Trade Capture 面试备忘

**90 道题与追问 · C++、并发、数据结构及交易后处理**

**只剩一晚时，先写 03 动态排名、06 成交更正、02 有界队列和 04 K 路归并。** 若已熟悉 SPSC，01 可以快速手写自测。再用 09 和 51 检查能否在 10 分钟内写对一道普通题。这里的顺序按补短板的收益排。

## 先看证据

[官方 JD][JD] 的团队用自研 sequencer 处理多资产成交与执行事件，逐步迁移旧供应商平台。工作包括接入、补充信息、校验、分配、发布、费用、对账、异常处理、回放、恢复及切换。Linux C++、并发、内存、网络、数据结构和 SQL 都在要求中。Aeron、SBE、零拷贝、Java 和 kdb+/q 属于加分经验。

**如何使用来源。** “技术复盘”提炼了现场编程的解题经验。“公开”指候选人的匿名报告或平台整理，可通过字母链接查阅出处。“推演”指基于岗位或常见追问设计的练习。LC 编号用于定位相近题型。具体接口、样例和追问按备考需求重构，题目顺序反映复习建议。

### 按时间选题

| 可用时间 | 建议怎么练 | 完成标准 |
|---|---|---|
| 30 分钟 | 03 动态排名 + 51 字符串加法 | 一道能运行的类设计，一道无越界的小题 |
| 90 分钟 | 03、06、02 各 25 分钟，最后 15 分钟讲 01 与 04 | 每题写一个正常用例、一个失败用例，能说明复杂度 |
| 两个晚上 | 第一晚 03、06、02、04，第二晚写 05、07、09、51，再口述 08、10、41、81–86 | 不看答案检查接口、恢复场景、内存序和项目证据 |

## 技术复盘

| 题型 | 关键情境 | 复盘与改进 |
|---|---|---|
| 线程同步与基础知识 | 三个线程输出 0,1,0,2,…,0,N，解释管道与 head 的系统调用、vector 扩容和指针引用。 | 从最后一轮谁唤醒谁开始检查，避免多余的一次等待。区分标准保证与实现细节。 |
| 订单簿 | 插入价量、整档删除、求最优 1,000 档总量。 | 有序 vector 加指数查找能减少搜索成本，但插入仍可能移动大量元素。先明确读写比例，再比较维护固定 K 的边界与总量。 |
| Ring buffer → SPSC | 先写单线程版本和测试，再添加并发支持。 | 生产者读取自己的写游标可用 relaxed。还要说明发布数据和归还槽位两个方向的同步，以及 false sharing。 |
| Bookstore 排名 | 新增书、改分、查询 Top 10。双堆和失效标记会增加更新和清理逻辑。 | 先用哈希索引与有序集合完成可变 K 的版本，得到测试结果后再讨论内存布局和堆优化。 |
| 合并多条链表 | 输入是一个装有多条已排序链表表头的 vector。 | 区分 K 路归并和单链表排序。先用小例子检查指针，再比较扫描 K 个头、堆和两两归并。另练 unique_ptr 的创建与传参，区分 weak_ptr 的语义。 |
| 定时器 | 写一个由 poll 驱动的 timer，支持指定时间触发。 | 明确回调是否能重新入队，扩展取消、重入和同一时刻的确定性排序。 |
| 多线程日志 | 设计多写者异步 logger。 | 分开讨论业务线程、队列和落盘线程。说明顺序范围、缓冲区满的处理与退出时如何排空。 |
| 静态多态 | 明确要求 CRTP 时，只有 `Base<Impl>` 持有 Impl 的组合转发无法满足条件。 | 复述约束，解释派生关系与静态分派，再修改代码。 |
| 带重力的推箱子模拟 | 给定指令序列，判断整串指令是否合法。只求最后状态会漏掉中间的非法操作。 | 写出能区分两种要求的最短反例，明确每一步的移动、碰撞、下落顺序，先验证规则再实现辅助函数。 |

**扩展练习。** 并发与容器可补充 SPMC、MPMC、LRU、LFU、L3 Order Book、Top 100 档、tuple 类型查询和可变参数模板。较长的限时题可练岛屿计数与 DSU、Feed Handler、仓库日志解析与冲突校验、时间区间查询，以及 PROCESS / STOP 机器轮转。

## 从复盘提炼的执行顺序

1. **先说返回什么。** “Let me check the expected output. Should I reject the first invalid command, or return the final state?” 先举一个能区分两种理解的反例。
2. **再说明谁是唯一写者和哪份数据有效。** 排名题说“每个 ID 只有一个有效排名项”。成交题说“每笔有效成交只贡献一次”。队列题说“槽位在交还前不能被覆盖”。
3. **用三句话说方案、复杂度、取舍。** “I’ll start with a hash index and an ordered set. Updates take logarithmic time, and reading K items takes linear time in K. Does that fit the expected workload?”
4. **最后才加优化。** 若面试官改变限制，明确新契约后再改。保留至少两个能暴露错误的测试。经验或项目聊得久时，先压缩扩展功能。

可按 45 分钟演练一次。0–5 分钟简历，5–8 分钟契约与样例，8–28 分钟基本实现，28–35 分钟测试，35–42 分钟追问，42–45 分钟反问。这是练习分配，实际以面试官为准。

## 01–10　最值得完整写一遍的题

### 01　Ring buffer → SPSC ｜技术复盘

> Implement a fixed-capacity FIFO, test it, then make it safe for one producer and one consumer.

约定实际容量是 N，满和空都返回 false。第一版可用 N+1 个槽留一个空位，先限定 int。生产者写 payload 后 release 发布写游标，消费者 acquire 观察写游标后读。消费者读完 release 发布读游标，生产者 acquire 确认可复用后再覆盖。各自读取自己的游标可 relaxed。谁写哪个变量比背内存序更重要。[实现参考][F1]

**测试**　容量 2，入 1、2，入 3 失败，出 1，再入 3，随后依次出 2、3，最后读空。双线程跑递增序列，检查无重无漏。  
**追问**　N=1、非 2 的幂、游标回绕、对象生命周期、false sharing、对端游标缓存、批量发布。把普通索引改为原子是否足够？进程间共享还要确认什么平台条件？

### 02　有界生产者消费者 ｜[公开 A][A] 为信号量同步，close 为推演

> Implement a bounded queue. Producers wait for space, consumers wait for data. How would you close it?

先约定 close 后拒绝新写、允许排空、重复 close 无害。若题目只指定阻塞语义，用一把 mutex、两个条件变量和谓词。若指定 [C++20 semaphore][F2]，用空位和可读元素两个计数，MPMC 下还要保护容器。信号量版本先实现基本协议，再讨论如何唤醒取消中的所有等待者。

**测试**　容量 1，满时写者阻塞后 close，写者应失败，旧元素仍能读出。另测空时多个读者被 close 唤醒。  
**追问**　虚假唤醒、notify_one 与 notify_all、元素构造抛异常时如何归还许可、锁外执行回调。伪造元素许可来唤醒读者会破坏计数含义。

### 03　Bookstore / 动态 Top-K ｜技术复盘

> Add a book, change its score, and return the K highest-rated books. Scores can go up or down.

先问同分顺序、重复新增、未知 ID、K 是否固定。建议直接写 `unordered_map<Id, set<Entry, Cmp>::iterator>` 和有序 `set`。比较器按 score 降序、ID 升序，避免分数相同的书合并。改分时删除旧排名并更新索引，查询从 begin 取前 K。更新 O(log N) 加平均 O(1) 哈希操作，查询 O(min(K,N))，空间 O(N)。

**测试**　A=10、B=10、C=9，前二为 A、B。A 降至 8 后应为 B、C。再测相同分值更新、K=0、K>N。  
**追问**　若需要固定 K 的总分，分成领先组与其余组，维护边界和总和。若改为按价格排名、按数量求和，要把排序键和累计值拆开。延迟删除的堆如何处理旧版本堆积和尾延迟？若插入新节点可能抛异常，怎样保留原排名？

### 04　合并多条有序链表 ｜技术复盘 · LC 23

> Given a vector of sorted linked-list heads, produce one sorted linked list.

先确认允许重连节点、输入彼此不共享节点、是否要求稳定。小根堆只放各非空链表的当前头。弹出最小值，保存 next、接到输出尾、压入后继。设输入有 K 个表头、合计 N 个节点，常见表述为 O(N log K)，严格计入扫描空表可写 O(K + N log(K+1))，辅助空间 O(K)。另一解为两两归并，每层扫描总节点一次。

**测试**　空 vector、全空、单表、[1,4] + [] + [1,3] → [1,1,3,4]，确认尾指针为空且无环。  
**追问**　输入是无限实时流时，空源暂时没有消息能否跳过？全局输出需要来自各源的下界、watermark 或共同序列保证。时间戳相同要给确定性次序。

### 05　LRU Cache ｜[公开 D][D] · LC 146

> Build a fixed-capacity LRU cache with average constant-time get and put.

`list` 保存从最近到最久的条目，哈希表保存指向链表节点的迭代器。命中用 splice 移到表头，更新不会重复插入，淘汰时同时处理两个索引。平均 O(1)，不保证最坏 O(1)。

**测试**　容量 2，put A、B，get A，put C，B 应消失。再测覆盖已有 key、容量 0 和未命中。  
**追问**　get 会改变顺序，不能直接当只读操作加共享锁。如何做 TTL、LFU、分片？缓存过期后重放旧成交会怎样？能否仅靠有界缓存实现永久去重？

### 06　成交台账与净仓 ｜[JD][JD] 推演

> Apply new trades, corrections and cancellations. Return the current position by account and instrument, even if an event is retried.

先声明练习协议。每笔成交按 (source, tradeId) 标识，每个修订带 version 和完整新状态。假设同一交易版本严格递增且连续，缺版暂存或报错。相同版本相同内容幂等，相同版本不同内容报冲突。旧事件不得回滚最新状态。若要检测任意历史版本冲突，需要保留相应历史摘要。

**不变量**　每个账户与品种的净量等于所属所有有效成交的有符号数量之和。校验通过后，在同一次一致性更新内扣旧贡献、加新贡献、保存版本。撤销保留版本或墓碑。若只是增量补丁，不可跳过前置版本。

| 输入 | A 的净量 | B 的净量 | 检查点 |
|---|---:|---:|---|
| t1 v1，A 买 100 | 100 | 0 | 首次入账 |
| 重发 t1 v1 | 100 | 0 | 幂等 |
| t1 v2，更正为 A 买 70 | 70 | 0 | 完整替换 |
| t1 v3，改分配至 B 买 70 | 0 | 70 | 跨键回冲 |
| t1 v4，撤销 | 0 | 0 | 保留撤销记录 |
| 重送 v2 | 0 | 0 | 旧版本不能复活 |

**追问**　卖出、局部成交、撤销早到、同版本冲突、未知品种、崩溃发生在扣旧与加新之间。订单撤单与已执行成交的冲销如何区分？[FIX 外汇交易后流程][F4] 与 [Trade Capture Report][F5] 提供术语背景，实际字段以对手方协议为准。

### 07　乱序、重复和缺口 ｜JD 推演

> Deliver events exactly in sequence within each source. Detect gaps and tolerate duplicates.

每个 (source, session) 维护 nextExpected 和有界 pending。seq 较小按协议查重，较大先缓存并请求补缺，等于期望则交付，随后连续排空。缓存若只查询下一项可用哈希表，需按范围查询时可用有序表。只在交付成功后推进约定的进度。

**测试**　从 1 开始，输入 1、3、3、2、5、4，输出 1、2、3、4、5。再测试相同序号不同数据、源重连换 session、缺口永不补齐。  
**追问**　内存上限与超时，永久缺口如何报警，快照能恢复哪些状态，哪些审计事件还须补齐？传输序号、全局处理序号和业务版本分别解决什么问题？

### 08　新旧系统对账 ｜JD 推演

> Reconcile two trade feeds. Report missing trades, field mismatches and duplicates.

先确定相同业务截止点、时区、币种、精度和匹配键。先检测重复和一对多分配，再比较两边相同版本的标准化记录。无序可做哈希连接，平均 O(N+M)。有序输入用双指针归并，需缓存的主要是当前重复键组。

**测试**　旧侧 A=100、B=20、D=5、D=5，新侧 A=90、C=30、D=5。应识别 A 值差、B 仅旧、C 仅新、D 旧侧重复。  
**追问**　旧侧一笔 block，新侧三笔 allocation 如何比？何时只是新侧落后？如何识别币种、净额相等但明细错误的情况？怎么安全地重跑补偿？

### 09　合并区间 ｜[公开 C][C] · [另一份 OA 报告 O][O] · LC 56

> Merge overlapping intervals. Would the answer change for half-open intervals?

按起点排序，只和输出尾段比较，右端取 max。对闭区间，起点等于上一段终点时有交集。半开区间若只合并有交集的段，比较应严格小于。若业务要压缩相邻序号段，则另外定义相邻合并。排序 O(N log N)。

**测试**　输入 [1,4]、[2,3]、[4,7]、[9,9]，闭区间输出 [1,7]、[9,9]。  
**追问**　实时插入一个缺口、收到补包后拆分区间、输出仍未补齐的序号段。边界计算注意整数上限。

### 10　API → DB 增量同步 ｜[公开 E][E]，分页和崩溃为推演

> Synchronize an API with a database. How do you resume if the process fails halfway?

先问 API 是否支持一致快照、稳定游标和删除通知。用稳定业务键与版本条件执行幂等 upsert。若进度和数据在同一数据库，尽量同一事务提交数据和 checkpoint。若跨系统，应允许重复读取并在目标端去重。不能先提交进度后落数据。

**测试**　跨页重复 ID、相同更新时间的多行、页面中途新增、写入后超时、恢复后再次收到旧版本。  
**追问**　仅按更新时间翻页会漏什么？无删除事件如何发现消失数据？若还需发消息，如何用事务 outbox、重试和下游幂等把失败窗口缩小？

## 11–25　并发、容器和小型组件

以下每行是一道独立练习。标有公开来源的行，只有题目方向来自该报告，具体约束与追问为延伸。未标来源的行是备考推演。

| 编号 | 题目 | 先讲清的关键点或追问 |
|---|---|---|
| 11 | 三个线程分别打印零、奇数、偶数，输出 0,1,0,2,…,0,N。LC 1116。 | 用三个许可或一个 turn 状态。测试 N=0、奇数收尾，如何让所有线程退出？ |
| 12 | 给线程不安全的字典加并发保护，实现 increment 和 getOrCreate。[公开 F][F] | 复合操作放在一个同步范围内。C++ 中避免通过故意触发数据竞争来证明错误，可用分离加锁的读改写演示丢更新。 |
| 13 | 实现线程安全引用计数，最后一个拥有者释放资源。[相关 G][G] | 先限定不支持 weak。已有有效所有权时增加计数、最后一次减少时的同步、不同实例与同一实例的区别。 |
| 14 | 实现 writer-preferred RWLock，禁止后来的 reader 插队。 | activeReaders、waitingWriters、writerActive。讨论持续写入导致读者饥饿。 |
| 15 | 实现固定线程池 submit / stop / join。 | 任务在锁外执行。stop 后拒绝新任务，区分排空和取消，任务抛异常怎么办？ |
| 16 | 实现多线程异步 logger。 | 每线程 SPSC 或共享有界队列。产生顺序、输出顺序、溢出、flush、关闭与线程退出。 |
| 17 | 实现 poll(now) 驱动的定时器。 | 最小堆按 deadline、ID 排序。取消后如何忽略旧项，回调新增同一时刻任务会不会无限循环？ |
| 18 | 将单写单读改为多个消费者，每条只交付一次。 | 领取位置与读完归还槽位是两件事。慢消费者读取期间，生产者何时可以覆盖？ |
| 19 | 改为广播，每个订阅者都得看到每条消息。 | 每个 reader 独立游标。最慢者限制复用，明确掉队、断开、回放政策。 |
| 20 | 有界 MPMC 环形队列，解释每槽序号的作用。 | 位置竞争与 payload 发布分开。预订后线程停顿时，后续操作的进展与返回语义是什么？ |
| 21 | 用两个线程发布只读配置，将指针与版本一起切换。[相关 N][N] | 一次发布与反复替换的生命周期差异。可从不可变快照和 [atomic shared_ptr][F6] 开始。 |
| 22 | LFU 缓存，同频按 LRU 淘汰。LC 460。 | key 索引、分频链表、minFreq。覆盖已有值是否加频，空桶和溢出怎么办？ |
| 23 | 实现 TTL 缓存，支持刷新和主动清理。 | key 表加到期堆或时间轮。旧到期事件要核对 generation，明确时间源。 |
| 24 | 给每个客户实现 1 秒最多 N 次请求的限流器。 | 明确精确滑窗或允许突发的 token bucket。处理边界、闲置客户释放与时钟回退。 |
| 25 | 实现可重用 barrier 或 countdown latch。 | barrier 需要 generation 以区分轮次，latch 一次到零。测试最后到达者与快速进入下一轮的线程。 |

## 26–40　Trade Capture 业务代码与系统设计

全部按 [JD][JD] 推演。短题可以从单线程内存版开始。若要求持久化、横向扩展或跨账户原子性，再扩展边界。

| 编号 | 题目 | 需要守住的约束 |
|---|---|---|
| 26 | 各来源可能复用 ID，写一个幂等事件接收器。 | 明确 ID 的命名空间、业务日和重置规则。区分同 ID 重发与同 ID 不同内容。 |
| 27 | 把多个 partial fills 汇总成已成交量、剩余量、VWAP。 | 保存累计数量与价量和，区分增量和累计报告。零分母、精度与溢出必须定义。 |
| 28 | 昨天的成交今天冲销，又收到原成交重发，如何修正持仓？ | 事件时间、入账日、有效日和版本链分离。保留反向记录和原始引用。 |
| 29 | 撤单请求在途时又收到 fill，再收到 cancel reject。 | 分开建模请求状态与成交状态。撤单意图不会抹掉有效成交。 |
| 30 | 把 101 股按 50%、30%、20% 分到账户，数量必须守恒。 | 若约定最大余数法，结果为 51、30、20。先定最小单位、并列顺序和负数反向规则。 |
| 31 | 分配完成后原成交从 101 改成 99，如何重分配？ | 冻结规则版本，计算新旧差额，保存父子关系，重试不能重复分配。 |
| 32 | 实现手续费规则引擎，支持 bps、每笔最低额、每股费率和阶梯费。 | 先定计费范围、逐档或整笔费率、舍入步骤、币种和优先级。 |
| 33 | 1 分钱费用要摊到 3 个账户，怎么分？ | 以最小货币单位运算，尾差规则须确定且可审计。整笔收费与逐账户计费可不同。 |
| 34 | 电子、语音及人工录入的成交如何标准化？ | 原始记录可追溯。识别同笔交易的多种表示，模糊匹配进入待处理队列。 |
| 35 | 缺少 instrument mapping 或账户主数据时如何做 enrichment？ | 隔离待补事件，保留版本、依赖和告警。重放时按当时生效的数据决定结果。 |
| 36 | 设计一个 sequencer。需要全局序还是只需分区序？ | 先给出顺序作用域和提交点。交易归属与账户汇总可能不同，说明跨分区协调成本。 |
| 37 | 从序号 S 的快照恢复，期间服务又收到新事件。 | 快照必须对应一致切点，回放 S 之后的日志，再去重衔接实时流。讨论外部副作用。 |
| 38 | 主实例发布后、收到 ACK 前宕机，备用实例如何接管？ | 区分日志提交和外部可见。稳定幂等键、fencing、重试和对账，说明剩余风险。 |
| 39 | 设计新旧平台并行运行、切流和回退。 | 先影子处理并对账，按冻结水位决定切换。同一外部指令只允许指定系统发送。回退要补齐差量。 |
| 40 | 处理期权行权、指派、合约 reset、部分或全部终止及人工修正。 | 明确合约与事件关系、生效日、版本、新生成的交易及权限。按租户与账户隔离查询和修正。 |

## 41–50　SQL、协议和 Linux

[JD][JD] 明列关系数据库与 SQL，其他开发岗位也有 [SQL 面经 R][R]。以下具体表结构是练习用的假设。

假设 `events(source, trade_id, version, event_id, ingest_seq, status, account, instrument, qty, price)`。假定同一 source 内 ingest_seq 唯一，qty 已带符号。先约定重复、冲突和取消的处理，再聚合。

| 编号 | 题目 | 关键判断 |
|---|---|---|
| 41 | 写 SQL 取每笔成交最新有效状态。 | 先查同版冲突。按 source、trade_id 分区，version 和 ingest_seq 倒序。先取 rn=1，再排除已撤销，顺序反了会复活旧交易。 |
| 42 | 找出重复 event_id，区分完全相同与同 ID 异内容。 | 按来源与 ID 做 GROUP BY/HAVING，再按规范化业务列比较。避免仅看行数。 |
| 43 | 找到每账户成交金额最大的三个品种。 | 最新有效状态 → 同币种金额聚合 → 分区排名。明确并列、合约乘数、净量还是总量。 |
| 44 | 用 SQL 对比 legacy 和 new 两张表。 | 先处理重复键，再做 FULL OUTER JOIN 或两侧 anti-join 加匹配差异。明确 NULL 比较。 |
| 45 | 同一成交的两个更新同时到达，如何防止较老版本覆盖较新版本？ | 唯一约束、带版本条件的原子更新、事务边界和重试。按查询模式选择复合索引。 |
| 46 | 写 TCP 长度前缀解帧器，处理半包、粘包、超长数据。 | 头部不足先等待，检查长度范围与大小端，再消费完整帧。避免用未经检查的长度做加法或分配。 |
| 47 | 零拷贝解析二进制消息，支持 SBE schema 升级。 | buffer 生命周期、对齐、字节序、blockLength、actingVersion、变长字段边界。下游异步使用时谁拥有存储？ |
| 48 | 写非阻塞 socket 发送循环，部分写入怎么办？ | 维护未发送偏移，处理 EINTR、EAGAIN、连接失败、背压、慢客户端和积压上限。 |
| 49 | Aeron 发布出现背压，你会丢、等还是落盘？ | 按业务语义选择。区分临时背压、未连接和关闭。限制重试，保留可观测进度。[Aeron 文档][F3] |
| 50 | 解释跨线程与跨进程 SPSC 的延迟差异，并设计实验。 | 固定核、NUMA、页预热、相同队列与消息、测单程和尾分位。共享映射下不能仅凭 VMA 数量断言谁更快。 |

## 51–70　公开面经与公司标签算法

优先顺序为 C++ 经历、其他开发岗、跨语言或校招，最后才是未注明岗位的标签。以下算法还要与 04、05、09 合起来看。[CodeJeet][S] 列出的 11 道已覆盖，标签不足以证明特定团队问过。所附链接指向面经或汇总页。

| 编号 | 题目与证据 | 解题切入点 |
|---|---|---|
| 51 | [字符串大整数相加][B]，同一份 [C++ 电话面摘要][B2]。近似 LC 415。 | 从末尾带进位累加，最后 reverse。测 999+1、不同位数、0、前导零。 |
| 52 | 合并两个有序数组。[公开 J][J]，可练 LC 88。 | 若左侧尾部有空间，从后向前，避免覆盖。再问 K 路和相同 key。 |
| 53 | 图遍历。[公开 K][K] | BFS / DFS，询问是否有向、非连通、是否需最短边数，入队时标记。 |
| 54 | 求第 K 小。[公开 K][K] | 确认输入结构。数组可用 nth_element，流式用大小 K 的最大堆。注意重复值是否算多次。 |
| 55 | 判断有向图是否为 DAG。[公开 L][L]，近似 LC 207。 | Kahn 统计出队数，或三色 DFS。测自环、断开分量和孤立点。 |
| 56 | Container With Most Water，LC 11。[公开 I][I]、[标签 S][S] | 双指针移动较短边，解释为何能放弃这一端。 |
| 57 | Trapping Rain Water，LC 42。[公开 I][I] | 左右边界最大值，低的一侧可以结算。区分与上一题的目标。 |
| 58 | 和能被 K 整除的子数组个数，LC 974。[公开 I][I] | 前缀同余计数，余数零初值为 1，处理负数与较大计数。 |
| 59 | 多线程读取海量记录，按 ID 汇总。[公开 I][I] 的 C++ 改编。 | 分块局部聚合后归并。注意记录边界、热点键、内存峰值和浮点累加顺序。 |
| 60 | Valid Parentheses，LC 20。[实习面经 W][W]、[标签 S][S] | 栈匹配。提前闭合、空串、非法字符。 |
| 61 | Best Time to Buy and Sell Stock，LC 121。[标签 S][S] | 一次买卖，维护此前最低价。只跌时是否允许不交易？ |
| 62 | Word Break，LC 139。[标签 S][S] | 前缀可达 DP，限制单词长度，说明子串拷贝成本。 |
| 63 | Validate BST，LC 98。[标签 S][S] | 中序严格递增或上下界传播。先定重复键政策，无需对极值加减 1。 |
| 64 | Path Sum III，LC 437。[标签 S][S] | 路径前缀和频次，递归返回时撤销，不能把另一分支计入。 |
| 65 | Broken Calculator，LC 991。[标签 S][S] | 逆向分析可选动作，处理目标不大于起点。 |
| 66 | Remove Invalid Parentheses，LC 301。[标签 S][S] | 最少删除与输出全部不同解，按层 BFS 或带剪枝回溯。 |
| 67 | Collect Coins in a Tree，LC 2603。[标签 S][S] | 先剪掉无币叶，再按收集半径同时剥两层，核对是否需回到原点。 |
| 68 | Count Palindromic Subsequences，LC 2484。[标签 S][S] | 按长度 5 的数字回文题练。固定中心，两侧数字对按相反顺序匹配。 |
| 69 | 最长公共子序列，LC 1143。[学生岗 T][T] | 二维前缀 DP，可滚动压缩。若要恢复序列，如何记录路径？ |
| 70 | 在双调数组中找目标。[Quant 面经 U][U] | 先定位峰，再分别对升序段与降序段二分，询问是否严格单调。 |

**低优先级旁支。** 还有 [Merging Palindromes][M]、[网格最大路径和][U]、[数学表达式解析与求导][V]。公开摘要没有给出全部限制。另有一份 [Python 小型类设计][Q] 提到堆，没有披露对象是什么。题面不足以判断是否与书店题相同。

## 71–80　C++ 现场写法和代码审查

| 编号 | 面试官可能怎样问 | 回答检查点 |
|---|---|---|
| 71 | 创建 unique_ptr，分别写一个借用、接管、重置它的函数。 | make_unique、T& / T*、按值 unique_ptr 加 move、需要改调用方句柄才用非常量左值引用。 |
| 72 | 给 B : A，A 没有虚析构，`shared_ptr<A>(new B)` 会怎样？ | 构造时指针类型为 B*，保留删除 B 的方式。对比先转成 A* 再构造，以及普通默认删除器 `unique_ptr<A>` 的风险。 |
| 73 | 显式声明 `~A() = default` 会阻止什么？默认构造一定 noexcept 吗？ | 用户声明析构会抑制隐式 move。区分 user-declared、user-provided、trivial。默认构造异常规格取决于基类、成员和初始化表达式。 |
| 74 | vector 连续十次 push_back(T{})，构造、拷贝、移动各几次？ | 容量增长策略、reserve、可拷贝性、移动是否 noexcept 都影响结果，标准没有统一扩容倍数。 |
| 75 | 写一个 CRTP 基类，再说明和模板组合转发的区别。 | Derived 继承 `Base<Derived>`，通过 `static_cast<Derived&>(*this)` 调派。避免构造析构期间依赖尚未有效的派生状态。 |
| 76 | 派生模板里声明 `typename B<T>::type x` 为什么需要消歧？ | 解释 dependent name、当前实例、类型上下文和标准版本，区分 this-> 查找与 typename。 |
| 77 | 编译期判断 tuple 中是否含 T，逆序打印参数包。历史题单。 | tuple_element、index_sequence、fold 或递归，空包、引用折叠和输出顺序。 |
| 78 | 手写一个限定类型的小 vector，或审查一次扩容的异常安全。 | 区分分配与构造，失败时逆向销毁已完成元素。若只能做可抛出的 move，可提供哪些保证？ |
| 79 | 找出哈希表保存 iterator 的生命周期 bug。何时用 flat hash map？ | 标准 unordered_map rehash 会使迭代器失效，引用规则不同。换平坦容器要重新核对保证。解释探测、删除与负载因子。 |
| 80 | mutex、atomic、relaxed 计数、发布普通 payload 的差别？[公开 N][N]、[G][G] | 多字段不变量、lost update、happens-before、锁自由保证。再问 GCC/Clang/LLVM、虚函数、weak_ptr 循环引用及 TCP/UDP。 |

## 81–90　从交易系统项目追问到岗位职责

以下英文问题以 FX 平台为例。只使用你能举证的系统细节，明确哪些组件由你负责，哪些是上下游团队负责。

| 编号 | 英文追问 | 建议准备的证据 |
|---|---|---|
| 81 | Walk me through a fill from execution to booking. Where does ownership change? | 选一笔 FX 成交，沿真实链路讲来源、标识、持久化、下游确认和补偿，说明 booking 的责任边界。 |
| 82 | How do you handle a fill that arrives while a cancellation is pending? | 用曾处理过的 deferred event 举例。若没有下一条消息触发重试，怎样保证进展？ |
| 83 | What changes when a system moves from market data to trade capture? | 对比可用快照恢复的状态与必须保留的逐笔经济事件。指出可合并的前提。 |
| 84 | Why partitioned SPSC queues? How do you order events across workers? | 解释工作线程的分区键、单写者、跨键操作、热点与慢消费者，别许诺不存在的全局序。 |
| 85 | How did you measure p99.9 and rule out misleading results? | 讲清起止点、消息分布、峰值负载、预热、样本量、排队时间与时钟。区分微基准、进程内链路和端到端时延。 |
| 86 | Why use Aeron for one flow and Solace for another? | 只讲实际使用的模式。分别说明顺序、背压、持久化、重连与可观测性，区分 transport 与业务确认。 |
| 87 | How would you verify that a faster FIX parser still accepts the right messages? | 标量参考实现做差分测试，覆盖截断、坏长度、重复字段、跨向量尾部及生产样本回放。 |
| 88 | How would you investigate a position break between the desk and finance? | 追踪成交 ID、版本、分配、汇率、费用、日期边界、下游水位和重放记录。先定位第一处分歧。 |
| 89 | Tell me about a migration where two systems had to coexist. | 用你参与的新旧平台经验讲灰度、差异率、停止条件与回退。说明实际做过哪些，哪些是对本岗位的方案。 |
| 90 | Why trade capture, and what would you need to learn beyond FX? | 从已有 execution、booking 接口、消息可靠性切入。对股票、期权等按真实接触深度回答，再说会怎样核对资产规则。 |

### 结束时可问对方

- “Which responsibilities does the Singapore team own end to end, and which are shared with the US team?”
- “Where is the hardest consistency problem today — sequencing, allocations, or reconciliation during migration?”
- “What would a successful first six months look like for this hire?”

## 来源索引

公开面经属于候选人自述或平台二次编辑。重复发布的同一经历按一份处理。技术资料用于核对概念，不构成面试题证据。

- JD · [Millennium 官方岗位 · Singapore · REQ-31464][JD]
- A · [Bengaluru C++ · semaphore 与生产者消费者 · 2026-06][A]
- B · [C++ Risk 中央团队 · 大整数加法 · 2024-10，公开摘要][B]
- B2 · [同一则 C++ 电话面试的题目摘要][B2]
- C · [Bangalore SWE · 45 分钟 Webex 和 HackerRank，区间合并、项目、数据库 · 2024-06][C]
- D · [SWE · LRU 与复杂度 · 2026-06，平台整理][D]
- E · [SWE · API 与数据库同步][E]
- F · [London Senior Developer · 非线程安全字典与修复 · 2024-01，其他语言][F]
- G · [Quant Developer · 智能指针、缓存、网络 · 2024-07，平台整理][G]
- I · [Python Quant Developer · 两道水量题、余数统计、多线程聚合][I]
- J · [Senior SWE · 合并有序数组与哈希表 · 2023-03][J]
- K · [Hong Kong Java Developer · 图遍历、第 K 小 · 2024-08][K]
- L · [SWE 校招 · 判断 DAG · 2025-12，平台整理][L]
- M · [SWE · 进程与线程、Merging Palindromes][M]
- N · [SWE 实习 · mutex、atomic 和编译器 · 2026-04][N]
- O · [SWE · 区间合并 OA、并发设计、分布式缓存][O]
- Q · [SWE · HackerRank 设计一个使用堆的 Python 类][Q]
- R · [New York 全栈 · 基础 SQL 与算法 · 2024-04][R]
- S · [CodeJeet · Millennium 公司标签题单，11 题][S]
- T · [SWE 学生岗 · 最长公共子序列][T]
- U · [Quantitative Analyst · 双调数组、网格 DP][U]
- V · [SWE 实习 · 表达式求导][V]
- W · [SWE 实习 · 括号合法性][W]
- F1 · [Folly ProducerConsumerQueue 文档][F1]
- F2 · [C++20 信号量][F2]
- F3 · [Aeron Publications & Subscriptions][F3]
- F4 · [FIX Trading Community · FX Post-Trade Recommended Practices][F4]
- F5 · [FIX 4.4 Trade Capture Report AE 字典][F5]
- F6 · [C++20 atomic 的 shared_ptr 特化][F6]

[JD]: https://career.mlp.com/careers/job/755959155615?domain=mlp.com
[A]: https://www.jointaro.com/interviews/companies/millennium/experiences/software-engineer-c-bengaluru-karnataka-june-23-2026-accepted-offer-positive-5f0290df/
[B]: https://www.1point3acres.com/bbs/tag/millennium-management-9708-2.html
[B2]: https://www.1point3acres.com/interview/thread/1090775
[C]: https://leetcode.com/discuss/post/6020524/Millennium-or-Software-Engineer-or-Bangalore-or-Aug-2024-Offer/
[D]: https://www.interviewquery.com/guides/millennium-software-engineer/experiences/14345
[E]: https://www.glassdoor.com/Interview/Write-an-algorithm-to-sync-API-data-with-a-database-How-would-you-improve-your-design-Do-you-see-any-issues-with-your-imp-QTN_8807178.htm
[F]: https://api.glassdoor.com/Interview/Millennium-Senior-Software-Developer-Interview-Questions-EI_IE850344.0%2C10_KO11%2C36.htm
[G]: https://www.interviewquery.com/guides/millennium-quantitative-analyst/experiences/28398
[I]: https://leetcode.com/discuss/post/7423863/
[J]: https://www.jointaro.com/interviews/companies/millennium/experiences/senior-software-engineer-tel-aviv-yafo-israel-march-1-2023-no-offer-negative-45ef402f/
[K]: https://www.jointaro.com/interviews/companies/millennium/experiences/java-developer-hong-kong-august-1-2024-no-offer-negative-251ee2df/
[L]: https://www.interviewquery.com/guides/millennium-software-engineer/experiences/14343
[M]: https://www.glassdoor.com/Interview/-What-is-the-difference-between-a-process-and-a-thread-What-is-a-Python-dict-When-would-you-use-a-Python-dict-instea-QTN_9116194.htm
[N]: https://prachub.com/interview-experiences/millennium-intern-software-engineer-interview-experience-cplusplus-concepts-after-earlier-tests
[O]: https://prachub.com/interview-experiences/millennium-software-engineer-interview-merge-intervals-oa-concurrency-lld-and-a-distributed-cache-design
[Q]: https://prachub.com/interview-experiences/a-python-class-design-task-and-a-division-head-interview-36697
[R]: https://www.jointaro.com/interviews/companies/millennium/experiences/full-stack-engineer-new-york-new-york-april-1-2024-declined-offer-positive-fa57cc85/
[S]: https://codejeet.com/company/millennium
[T]: https://www.glassdoor.com/Interview/Longest-Common-Subsequence-You-can-see-this-is-kind-of-a-Leetcode-question-QTN_8498540.htm
[U]: https://www.glassdoor.com/Interview/5-6-rounds-mix-of-coding-probability-puzzles-resume-and-finance-Standard-questions-on-dynamic-programming-questions-QTN_8426706.htm
[V]: https://www.glassdoor.com/Interview/They-asked-me-to-build-a-mathematical-parser-which-allows-for-differentiation-follow-up-would-be-integration-but-i-did-no-QTN_8837634.htm
[W]: https://www.glassdoor.com/Interview/They-asked-about-Valid-Parentheses-QTN_8761047.htm
[F1]: https://github.com/facebook/folly/blob/main/folly/docs/ProducerConsumerQueue.md
[F2]: https://en.cppreference.com/cpp/header/semaphore
[F3]: https://aeron.io/docs/aeron/publications-subscriptions/
[F4]: https://www.fixtrading.org/wp-content/uploads/download-manager-files/FIX-Recommended-Practices-FX-Post-trade-v0.08.pdf#page=18
[F5]: https://www.onixs.biz/fix-dictionary/4.4/msgType_AE_6569.html
[F6]: https://en.cppreference.com/cpp/memory/shared_ptr/atomic2
