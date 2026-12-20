# C++ 内存序面试笔记 | 什么时候用 memory_order_acq_rel？

**先问这个操作要传递什么。** 如果同一次原子读改写（read-modify-write，RMW）既要接收别人发布的状态，又要发布自己之前的工作，优先考虑 `acq_rel`。如果正确性还要求两个线程不能同时漏看对方的发布，就要另行证明跨变量的顺序。

| 场景 | 可选内存序 | 判断依据 |
|---|---|---|
| 统计消息数、分配唯一序号 | `fetch_add(relaxed)` | 只要求原子性，不通过计数传递其他数据 |
| SPSC 发布与消费一个槽 | 发布索引用 `release`，观察索引用 `acquire` | 生产者和消费者各自通过对方的索引接收数据或复用许可 |
| 交换独占所有权 | `exchange(acq_rel)` | 发布新对象，同时接收旧对象 |
| 最后一个 worker 汇总结果 | `fetch_sub(acq_rel)` | 发布本线程的结果，最后到达者读取所有结果 |
| 引用计数归零销毁 | `fetch_sub(acq_rel)` | 最后一个持有者需要在销毁前接收之前的释放 |
| 双方各写一个变量、再查对方 | 先用 `seq_cst` 验证算法 | 如果双方同时读旧值会出错，单靠两组 release/acquire 可能不够 |

## 1. 原理 | Acquire、Release 与 acq_rel

- **Release 发布**。将本线程中排在发布操作之前的访问，传递给与之同步的接收方。
- **Acquire 接收**。当 acquire 从同一原子对象的对应 release 或其 release sequence 读取时，建立 synchronizes-with。此前发布的访问 happens-before 接收方随后进行的访问。
- **Acq_rel 双向传递**。在一次 RMW 中，读旧值的一侧具有 acquire 语义，写新值的一侧具有 release 语义。即使程序丢弃返回值，RMW 仍有读的一侧。
- **Seq_cst 全序**。所有 SC 操作和 SC 栅栏共享一个满足标准约束的全序。普通访问和弱序原子操作不会自动全部加入这个顺序。

**读到了哪个写入，比两个值是否相等更重要。** Acquire 不承诺读取墙上时钟意义下的最新值。每个原子对象有自己的修改顺序（modification order），不同对象的修改顺序不能随意拼成全局顺序。

| C++20 操作 | 可以传 `acq_rel` 吗？ | 说明 |
|---|---|---|
| `load` / `store` | 否 | 纯读可用 acquire，纯写可用 release |
| `exchange`、`fetch_add`、`fetch_sub` | 可以 | 都是 RMW |
| CAS 成功 | 可以 | 读取旧值并写入新值 |
| CAS 失败 | 否 | 只有读取，失败序可选 relaxed、acquire、seq_cst |
| `atomic_thread_fence` | 可以 | 需要配合原子操作证明同步，不能当作 SC 栅栏的通用替代品 |

例如 `compare_exchange_weak(expected, desired, acq_rel, acquire)` 在失败时将观察到的值写回 expected。如果失败后只重试且不依赖该值访问其他数据，常可用 relaxed 失败序。只传一个 acq_rel 参数时，失败序自动取 acquire。

## 2. 两个真正需要双向传递的例子

以下四个 C++20 代码块可按顺序合并编译。示例先写出容易证明的内存序，未追求最弱内存序。

### 2.1 用 exchange 交换独占所有权

两个线程各持有一个独占的行情缓冲区，另有一个缓冲区在共享槽中。每个线程填完自己的缓冲区，交给槽，同时取回槽中原来的缓冲区。

```cpp
#include <array>
#include <atomic>
#include <optional>
#include <vector>

struct Quote { int bid; int ask; };

Quote* swap_buffer(std::atomic<Quote*>& slot, Quote* mine) {
    return slot.exchange(mine, std::memory_order_acq_rel);
}
```

**前提**　所有缓冲区都存活且互不重叠。槽初始值在线程启动前准备好。调用者交出 mine 后停止访问它，只能使用取回的缓冲区。其他线程不得通过 load 借用槽里的裸指针。

| 如果仅用 | 缺少的保证 |
|---|---|
| release | 能发布 mine，但不能据此安全读取另一线程交出的普通字段 |
| acquire | 能接收旧缓冲区，但不能据此把对 mine 的修改传给下一位持有者 |
| acq_rel | 两个方向都覆盖，且同一槽的 RMW 原子地转移所有权 |

这也解释了为什么普通读者通过 `ptr.load()` 借用快照时，写者不能仅靠 `exchange(acq_rel)` 就立即删除旧对象。借用者可能还在访问它。

### 2.2 最后到达的 worker 汇总结果

```cpp
struct Batch {
    std::array<int, 4> results{};
    std::atomic<int> remaining{4};

    std::optional<long long> finish(unsigned id, int value) {
        results[id] = value;
        if (remaining.fetch_sub(1, std::memory_order_acq_rel) != 1)
            return std::nullopt;

        long long total = 0;
        for (int x : results) total += x;
        return total;
    }
};
```

四个线程各调用一次，每个线程独占一个 id（0 到 3）。每次 RMW 读取该计数器修改顺序中紧邻的前一个值。每个线程先写结果，再 release 递减。后续 RMW 通过 acquire 接收前序工作，并通过 release 继续传递。最后一个读到旧值 1 的线程可以安全汇总。各线程写不同数组元素，汇总前没有线程读其他人的结果。

**面试追问**　为什么不能只用 relaxed？它能选出唯一的最后到达者，却没有给普通数组元素建立所需的 happens-before，汇总可能产生数据竞争。即使需要 `fetch_sub` 的返回值，也不能仅凭这一点决定内存序。

**与 shared_ptr 的联系**　已持有有效强引用时，增加强引用计数通常可用 relaxed。递减可统一用 acq_rel，也可用 release 递减，仅在旧值为 1 时执行 acquire fence 再销毁。后者依赖正确的引用所有权协议和计数器上的 release sequence。引用计数不负责同步对象内容的并发修改。

## 3. 两个原子变量相互依赖 | Store Buffering

假设 x 和 y 初始均为 0，两个线程各调用一次，返回值在线程 join 后检查。

```cpp
struct StoreBuffering {
    std::atomic<int> x{0}, y{0};

    int thread_a() {
        x.store(1, std::memory_order_release);
        return y.load(std::memory_order_acquire);
    }
    int thread_b() {
        y.store(1, std::memory_order_release);
        return x.load(std::memory_order_acquire);
    }
};
```

**两边都返回 0 是 C++ 允许的结果。** 各线程内的 store 依然 sequenced-before 自己的 load。问题在于两个 load 都可以读到初始值，于是双方都没有从对方的 release 接收状态。即使把两次 store 都换成 `exchange(1, acq_rel)`，在 C++ 抽象内存模型中，两个不同对象上的 RMW 也不会自动建立所需的跨线程顺序。

| 典型场景 | A 先发布，再检查 | B 先发布，再检查 | 同时漏看对方的后果 |
|---|---|---|---|
| Dekker 风格的互斥尝试 | 声明想进入，检查 B 的意图 | 声明想进入，检查 A 的意图 | 同时进入临界区。完整算法还需解决冲突和进度 |
| Worker 休眠 | 发布有任务，检查 worker 是否准备睡眠 | 声明准备睡眠，复查是否有任务 | 生产者跳过通知，worker 带着未处理任务休眠 |
| Hazard Pointer | 公布受保护地址，复查共享入口 | 移除旧地址，扫描保护槽 | 读者验证成功，写者却提前删除 |
| 简化 EBR | 公布活跃代数，再读共享入口 | 移除旧对象，再检查活跃代数 | 写者误判读者空闲，读者仍取得旧指针 |

**休眠还有第二个竞态**　即使全用 SC，也可能在检查和真正睡下之间收到通知。实际实现要用带谓词的等待协议，例如对单调工作序号使用 `atomic::wait`，生产者先更新序号再通知，消费者在观察序号后复查队列再等待。

**为什么 SPSC 常用 acquire/release 就够？** 正确实现中，生产者看见旧消费进度时最多暂缓复用，消费者看见旧发布进度时最多暂缓读取。一旦确认可以访问槽，对应的 release/acquire 链保证数据可见性和安全复用。判断依据是旧值会让线程保守等待，还是授予本来不该有的访问权限。

## 4. Hazard Pointer | 为什么写者的 acq_rel exchange 不够？

下面用一个读者、一个写者和一个不可变快照演示。每次发布新建对象，退役对象不再挂回。假设分配成功、目标平台允许复制和比较已失效的候选地址。所有线程退出后才能析构。多读者版见 [HP 与 EBR 最简实现](../quick/Hazard_Pointer_and_EBR_CN.md)。

```cpp
struct Snapshot {
    std::atomic<Quote*> ptr{nullptr};
    std::atomic<Quote*> hp{nullptr};
    std::vector<Quote*> retired;  // 仅写者访问

    std::optional<Quote> read() noexcept {
        Quote* candidate;
        Quote* p;
        do {
            candidate = ptr.load(std::memory_order_relaxed);
            hp.store(candidate, std::memory_order_seq_cst);  // R1
            p = ptr.load(std::memory_order_seq_cst);         // R2
        } while (p != candidate);

        std::optional<Quote> copy;
        if (p) copy = *p;  // 验证后才解引用，使用复查取得的指针
        hp.store(nullptr, std::memory_order_seq_cst);
        return copy;
    }

    void publish(Quote value) {
        auto* old = ptr.exchange(new Quote(value),
                                 std::memory_order_seq_cst); // W1
        if (old) retired.push_back(old);
        reclaim();
    }

    void reclaim() {
        auto* protected_ptr = hp.load(std::memory_order_seq_cst); // W2
        std::erase_if(retired, [protected_ptr](Quote* p) {
            if (p == protected_ptr) return false;
            delete p;
            return true;
        });
    }

    ~Snapshot() {
        delete ptr.load();
        for (auto* p : retired) delete p;
    }
};
```

### 反例与全序证明

设入口最初指向 A，保护槽为空，写者将 A 换成 B。只分析读者尚未清槽、期间没有地址复用的一轮尝试。

| 操作 | 弱化后的内存序 | 危险结果 |
|---|---|---|
| R1 公布 A | release | 写者可能还没观察到 A |
| R2 复查 ptr | acquire | 读到 A，认为验证成功 |
| W1 将 A 换成 B | acq_rel | 原子地摘下 A |
| W2 检查 hp | acquire | 读到初始空值，决定释放 A |

如果 R2 与 W2 同时读旧值，读者可能访问已释放对象。W1 的 acquire 读取的是 **ptr** 上的旧值，读者在 **hp** 上发布保护，W1 不能直接接收那次发布。

将关键操作设为 SC 后，假定危险结果成立，尝试把四步排进同一个全序。

1. 读者的程序顺序要求 R1 < R2。
2. R2 仍看到 A，要求 R2 < W1。
3. 写者的程序顺序要求 W1 < W2。
4. W2 看到初始空槽，要求 W2 < R1。

合并得到 **R1 < R2 < W1 < W2 < R1**，全序中不可能有环。若 W2 读到的是读者用完后清槽的空值，则释放安全，第四条推断也不再适用。

**三个容易混淆的细节**

- 第一次 load 只取候选地址，可用 relaxed。发布保护后的第二次 load 才验证入口并接收对象初始化。删除复查后，即使全部 SC 仍然可能在首次读取与公布之间发生回收。
- 这里选 SC 方便证明。换用栅栏或重新设计协议时，要重新论证发布、验证、扫描和清槽。单独加一个 acq_rel fence 不能直接套用上述全序证明。
- HP 保护对象生命周期。地址相等不能证明没有经历 A → B → A。依赖对象身份或历史状态的算法要另行处理 ABA。

## 5. 面试回答 | Interview answers

### Q1. 什么时候用 acq_rel？ / When do you use acq_rel?

**中**　我先看同一次原子读改写是否既要接收之前发布的数据，又要发布自己的工作。例如交换独占缓冲区时，我要读对方交出的内容，也要让下一位持有者看到我写入的内容。只分配唯一序号时，relaxed 通常就够了。

**EN**　I use acquire-release on a read-modify-write operation when I need to consume previously published data and publish my own work in the same step. When I exchange buffers, I need to see the contents of the buffer I receive and make my own writes visible to the next owner. For a unique ticket number, relaxed is usually enough.

### Q2. 两个原子变量是否意味着需要 seq_cst？ / Do two atomics imply a need for sequential consistency?

**中**　我会检查双方同时读到旧值会发生什么。如果两个线程各自发布状态再检查对方，两个 acquire 都可能错过对方的 release。若这会破坏互斥或导致提前回收，就需要额外排序，或者改变协议。正确的 SPSC 队列允许旧索引让线程暂时等待。

**EN**　I ask what happens if both threads read stale values. If each thread publishes its own state and checks the other thread’s state, both loads can miss the other thread’s release. If that breaks mutual exclusion or allows premature reclamation, I need stronger ordering or a different protocol. In a correctly designed SPSC queue, stale indices can simply delay progress.

### Q3. Hazard Pointer 为什么要复查并使用 SC？ / Why revalidate the pointer and use SC here?

**中**　首次读取和公布保护之间，对象可能已被移除，所以解引用之前要复查。复查本身还不够，读者可能仍看到旧入口，同时写者看到空保护槽。把关键操作放入同一个 SC 全序后，这两个结果同时出现会要求顺序成环，因此可以排除。

**EN**　The node can be removed between my first load and the publication of my hazard pointer, so I revalidate before dereferencing it. With only acquire and release, my validation can still see the old pointer while the writer sees an empty hazard slot. In this implementation, those observations would require a cycle in the sequentially consistent order, which is impossible.

### Q4. CAS 失败为什么不能用 acq_rel？ / Why is acq_rel invalid on CAS failure?

**中**　失败的 CAS 只有读取，没有可用于发布的写入。如果我要通过更新后的 expected 读取已发布的数据，我会考虑 acquire。若只需要数值重试，通常可用 relaxed。

**EN**　A failed CAS performs a load. There is no write to carry release semantics. I use acquire if I need to consume data published through the observed value. If I only need the value to retry, relaxed is often sufficient.

## 标准参考

- [C++ 工作草案 · atomics.order](https://eel.is/c++draft/atomics.order) — 同步条件与 SC 全序
- [C++ 工作草案 · atomics.types.operations](https://eel.is/c++draft/atomics.types.operations) — load、store、exchange 与 CAS 的内存序限制
- [C++ 工作草案 · atomics.fences](https://eel.is/c++draft/atomics.fences) — 栅栏与原子操作如何建立同步
- [C++ 工作草案 · saferecl.hp](https://eel.is/c++draft/saferecl.hp) — 标准 Hazard Pointer 接口与保护期
