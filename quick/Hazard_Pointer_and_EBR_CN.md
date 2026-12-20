# Hazard Pointer 与 Epoch-Based Reclamation（EBR）面试速记

**共同问题**　`ptr.exchange(B)` 让后来的读者看到 B，但先前读到 A 的线程可能仍在使用 A。原子操作只替换指针，A 的生命周期需要单独管理。

| 面试问题 | Hazard Pointer（HP） | Epoch-Based Reclamation（EBR） |
|---|---|---|
| 读者声明什么？ | 我可能正在用地址 A | 我从第 e 代开始读 |
| 读路径顺序 | 读指针 → 公布地址 → 复查 → 使用 → 清空 | 公布代数 → 读指针 → 使用 → 标记退出 |
| 何时能释放已移除的 A？ | 所有槽都没有保护 A | A 的退役代数严格小于所有活跃读者的代数 |
| 读者长时间暂停 | 本例中一个槽最多直接保护一个对象 | 该代及以后退役的对象可能一直积压 |

**先区分三个动作**　Unlink 把 A 从共享入口摘掉，Retire 把 A 放进待回收列表，Reclaim 确认安全后才执行 `delete`。只做 `ptr.load()` 再查 HP 就释放，会留下一个仍可被读到的悬空指针。

## 共同假设与代码

下面三个 C++ 代码块按顺序放入同一个 C++20 源文件即可。两种方案都返回快照中一个字段的副本，便于看清保护何时结束。

- 单写者、多读者。每个读者独占一个固定的 `tid < N`，同一槽不嵌套使用。只有写者操作退役列表和调用 `reclaim()`。
- 每次发布新建的不可变对象，只有一个共享入口。禁止将退役对象重新挂回。裸指针与引用不能逃出保护区。
- 所有原子操作默认 `seq_cst`。示例假设分配成功，EBR 计数不回绕且不碰到哨兵值。析构前必须停止并 join 所有访问线程。

```cpp
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

constexpr std::size_t N = 16;
struct Node { int value; };
```

## 1. Hazard Pointer

**先保护，再验证，验证成功后才解引用。** 每个读者只写自己的槽，写者扫描所有槽。以下实现假设目标平台允许复制和比较可能已经失效的候选指针，验证后使用第二次加载得到的指针。

```cpp
struct HP {
    struct alignas(64) Slot { std::atomic<Node*> hp{nullptr}; };
    std::array<Slot, N> slots{};
    std::atomic<Node*> ptr{nullptr};
    std::vector<Node*> retired;

    std::optional<int> read(std::size_t tid) noexcept {
        auto& hp = slots[tid].hp;
        Node* candidate;
        Node* p;
        do {
            candidate = ptr.load();
            hp.store(candidate);
            p = ptr.load();              // 验证共享入口
        } while (p != candidate);

        std::optional<int> result;
        if (p) result = p->value;         // 首次解引用
        hp.store(nullptr);
        return result;
    }

    void update(int value) {
        Node* old = ptr.exchange(new Node{value});
        if (old) retired.push_back(old);
        reclaim();
    }

    void reclaim() {
        std::erase_if(retired, [&](Node* old) {
            for (auto& s : slots)
                if (s.hp.load() == old) return false; // 留到下次
            delete old;
            return true;
        });
    }

    ~HP() { // 所有线程已经退出
        delete ptr.load();
        for (auto* p : retired) delete p;
    }
};
```

### 追问：为什么要读两次 ptr？

| 时刻 | Reader | Writer |
|---|---|---|
| 1 | 第一次读到 A，随后暂停 | |
| 2 | | 用 B 替换 A，扫描未见保护，释放 A |
| 3 | 公布候选地址 A，尚未解引用 | |
| 4 | 复查读到 B，重试 | |

如果省略复查，第 4 步就可能访问已经释放的 A。反过来，若复查在移除前成功，顺序一致的操作满足 **公布 A → 复查 A → 移除 A → 扫描槽**。扫描时读者要么已经用完，要么槽内仍有 A，写者必须保留它。

复查保证这里可以读取当前快照。地址相同不能证明中间没发生过 A → B → A，依赖节点身份或历史状态的 CAS 算法仍需单独分析 ABA。

## 2. Epoch-Based Reclamation

这里采用单调递增的全局代数与最小活跃代数。写者先替换指针，再推进代数，给旧对象记下 `fetch_add` 返回的**旧值**。

```cpp
struct EBR {
    using Epoch = std::uint64_t;
    static constexpr Epoch inactive = std::numeric_limits<Epoch>::max();
    struct alignas(64) Slot { std::atomic<Epoch> epoch{inactive}; };
    struct Retired { Node* node; Epoch epoch; };

    std::array<Slot, N> slots{};
    std::atomic<Epoch> global{0};
    std::atomic<Node*> ptr{nullptr};
    std::vector<Retired> retired;

    std::optional<int> read(std::size_t tid) noexcept {
        auto& local = slots[tid].epoch;
        local.store(global.load());       // 先进入保护区
        Node* p = ptr.load();
        std::optional<int> result;
        if (p) result = p->value;
        local.store(inactive);            // 最后一次访问之后退出
        return result;
    }

    void update(int value) {
        Node* old = ptr.exchange(new Node{value});
        Epoch e = global.fetch_add(1);
        if (old) retired.push_back({old, e});
        reclaim();
    }

    void reclaim() {
        Epoch minActive = inactive;
        for (auto& s : slots)
            minActive = std::min(minActive, s.epoch.load());

        std::erase_if(retired, [minActive](const Retired& r) {
            if (r.epoch >= minActive) return false;
            delete r.node;
            return true;
        });
    }

    ~EBR() { // 所有线程已经退出
        delete ptr.load();
        for (auto& r : retired) delete r.node;
    }
};
```

### 追问：为什么必须用严格小于？

| 操作 | R1 | R2 | 能否回收 A？ |
|---|---|---|---|
| R1 进入并读到 A | 10 | 空闲 | A 仍在共享入口 |
| 写者换入 B，A 记为 10，全局推进到 11 | 10 | 空闲 | 不能，R1 可能还在用 A |
| R2 进入并读到 B | 10 | 11 | 不能，10 与最小值相等 |
| R1 退出，写者再次扫描 | 空闲 | 11 | 可以，10 < 11 |

如果用 `<=`，第二行就可能提前释放 A。所有读者都退出时，最小值为哨兵，所有已退役对象均可回收。

### 追问：读了 global，还没公布就被暂停，安全吗？

在本例中安全。此时读者还没有读取共享指针。如果写者已经换入 B 并释放 A，读者恢复后即使公布旧代数 10，也只能从共享入口读到 B 或后续对象。旧代数只会推迟回收。

反过来，任何读到旧 A 的读者必定在 A 被移除之前就公布了不晚于 A 退役代数的值。只要它还在使用 A，扫描就不可能得到更大的最小值。这也说明了为什么**不能先推进代数再移除 A**，否则新一代读者仍可能读到 A。

经典三代轮转实现通常限制代数推进，确认活跃线程都进入当前代或已退出后才能继续推进。这里每次更新都推进，安全性来自逐项比较。不能直接按 `epoch % 3` 轮转并释放两代前的对象。

## 3. 内存序与工程取舍

**能否把所有 store 改成 release、load 改成 acquire、exchange 改成 acq_rel？** 不能直接这样替换。以 HP 为例，读者先写槽再读入口，写者先换入口再读槽。弱化后允许双方都读到旧值，读者复查仍看到 A，写者却看到空槽。两个 acquire 都没有读到对方需要发布的值，无法建立所需的同步关系。EBR 同样需要证明公布代数与随后读取入口的顺序。

| 成本 | HP | 本文的 EBR |
|---|---|---|
| 读者 | 更新频繁时验证可能重试 | 一次进入与退出可覆盖多次访问 |
| 一次回收，N 个槽、R 个退役对象 | 最坏 O(NR) | O(N + R) |
| 主要风险 | 槽数不足，保护范围提前结束 | 最慢读者导致退役列表持续增长 |

- **低延迟场景**：对只读行情快照，若读区短且线程调度可控，可先评估 EBR。若某个读者可能长期暂停且只需持有一个快照，HP 更易限制它直接阻塞的回收量。比较尾延迟时也要测积压量和批量析构耗时。
- **生产实现**：示例每次写入都扫描，便于推导。实际可批量扫描，并在空闲期主动回收。若读区会抛异常或提前返回，用 RAII 清槽。写者还需处理退役列表分配失败，例如在交换前预留足够空间。
- **边界**：两种机制都只处理生命周期。并发修改对象字段仍需独立同步。`alignas(64)` 用来减少常见平台上的伪共享。内存分配、容器扩容和析构都可能阻塞，不能据此声称整个实现是 lock-free。

**面试收尾**　HP 先拿候选地址，所以必须复查。这里的 EBR 先声明保护区，再取指针，所以读者不用复查，代价是一个暂停的读者可能让许多无关对象也无法释放。
