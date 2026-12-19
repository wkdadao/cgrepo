# Flat Hash Map 与 SwissTable｜C++ 低延迟面试笔记

**面试前 5 分钟**　先读英文速答，再手算第 2 节的 `0x0204`，解释第 4 节的删除反例，最后用第 7 节的订单回放收尾。

[选型](#choice) · [SwissTable 查找](#lookup) · [Memory Layout](#layout) · [C++20 手写题](#code) · [插入与删除](#erase) · [性能推导](#cost) · [C++ 陷阱](#cpp) · [HFT 回放](#replay) · [追问自测](#questions) · [源码](#sources)

## 60 秒英文速答

> A flat hash map typically stores entries inline in an array. Compared with a node-based map, this avoids per-entry allocations and often reduces dependent pointer loads. The trade-off is that growing the table can move entries and invalidate pointers.
>
> SwissTable keeps one control byte per slot. Part of the hash selects the starting position, and a seven-bit fingerprint filters candidates. On an SSE2 path, one comparison checks sixteen control bytes. We only compare full keys for matching fingerprints. If none matches and the group contains an empty slot, the lookup can stop. A deleted slot alone doesn't let us stop.
>
> For an order gateway, I'd replay inserts, lookups and cancels in their original order. I'd measure probe lengths, key comparisons and p99.9 latency separately for hits, misses and updates. If orders need stable addresses, I'd keep them in a pool and store handles in the map.

**白板上先写这条不变量**：只要 Key 仍在表里，沿它的探测序列查找，就不能在到达目标之前遇到合法的终止条件。所有删除策略都得维护它。

<a id="choice"></a>
## 1. 先区分三个设计维度

- **元素放在哪里**：内联 Slot、独立 Node，或紧凑 Value Array 加索引。决定间接访问、迭代效率、对象搬迁与地址稳定性。
- **冲突后去哪里**：线性探测、三角数探测、双重散列。Robin Hood 还规定碰撞时谁留下，通常让已走得更远的元素优先。
- **查找如何排除候选和终止**：完整 Key、短指纹、空槽、探测距离或溢出信息。SIMD 是加速筛选的一种手段。

例如 Abseil 的 flat 和 node 变体可以使用相似的探测机制，却提供不同的对象地址保证。C++23 的 `std::flat_map` 是有序关联容器，默认使用两个按下标对应的 vector，键序列有序，查找 O(log N)，中间插入通常 O(N)。

| 方案 | 核心机制 | 适合拿来比较的场景 | 主要代价 |
|---|---|---|---|
| 常见 `std::unordered_map` 实现 | Bucket 与独立节点 | 需要 rehash 后保留元素引用 | 依赖指针加载、节点分配 |
| Linear Probing | 连续扫描，局部性好 | 小整数、低负载、固定容量 | Primary clustering，miss 可能很长 |
| Robin Hood | 按 DIB 交换，查找可提前终止 | 希望缩小探测距离的方差 | 插入、删除可能连续搬移 |
| Abseil SwissTable | 7-bit 指纹、分组探测 | 小对象随机访问，完整比较昂贵的 Key | 元数据到 Slot 存在依赖，扩容搬迁 |
| Folly F14 | 14 路 Chunk、Tag、溢出计数 | 按需要选 Value、Node 或 Vector | 维护溢出状态，布局影响间接访问 |
| Boost unordered_flat_map | 15 个 reduced hash 加 1 个 overflow byte | 希望尽早排除某类 miss | 溢出位可能保守地要求继续探测 |
| Dense index + vector | 桶存索引，元素紧凑排列 | 常遍历全部活跃订单 | 多一次索引，删除可能要修复被搬元素的索引 |
| Direct array | 紧凑 ID 直接寻址 | 已归一化的 SymbolId | 稀疏 ID 浪费内存，需检查范围和有效性 |

**追问**：F14 和 Boost 的溢出信息有什么用？如果插入曾越过某个组，后续查找可能也要越过它。F14 可用计数维护这种依赖，Boost 用位图按 hash 类别做保守判断。目标位为零能排除后续候选，置位仅意味着仍有可能。

<a id="lookup"></a>
## 2. SwissTable 的一次 find

<a id="layout"></a>
### 2.1 Memory Layout：Key 和 Value 分开放吗？

**英文速答**

> In Abseil’s flat hash map, the control bytes are separate, but each occupied slot stores the key and value together. SIMD scans the control bytes first. When a lookup hits and immediately uses a small value, the key and value often share a cache line. For a large order object, I’d also benchmark a compact handle into a stable pool.

**白板画法**：先画 Ctrl 数组，再画 Slot 数组。用同一个下标 `i` 把 `ctrl[i]` 连到 `slots[i].key` 和 `slots[i].value`。两个区域可以来自同一次分配。分区存放与分配次数是两个问题。

#### 三种布局放在一起看

下面只展示字段布局。假设 N 为槽位数，Key、Value 都是 8B 整数。省略 sentinel、镜像字节、原始存储与对象生命周期管理。

```cpp
using K = std::uint64_t;
using V = std::uint64_t;

// A. AoS：每个槽自带状态
struct Slot { K key; V value; std::int8_t ctrl; };
Slot a[N];

// B. SwissTable 风格：控制字节独立，K/V 成对
struct Entry { K key; V value; };
std::int8_t ctrl_b[N];
Entry b[N];

// C. 完全 SoA：控制字节、Key、Value 各有自己的数组
std::int8_t ctrl_c[N];
K keys[N];
V values[N];
```

| 对比项 | A · AoS | B · SwissTable 风格 | C · 完全 SoA |
|---|---|---|---|
| 每个逻辑槽的典型空间 | 24B，含 7B 尾部填充 | 1 + 16 = 17B | 1 + 8 + 8 = 17B |
| 相邻 Key 的地址间距 | 24B | 16B | 8B |
| 初筛 16 个位置 | 状态分散在 16 个结构体内 | 连续 16B Ctrl | 连续 16B Ctrl |
| 指纹命中后 | 读 `a[i].key` | 读 `b[i].key` | 读 `keys[i]` |
| 命中后消费 Value | `a[i].value` | `b[i].value` | `values[i]` |

以上按常见 8B 对齐 ABI 估算，实际用 `sizeof` 和 `alignof` 核实。**每槽成本不等于每个有效元素的成本**。例如占用率为 7/8 时，B 平均约为 `17 ÷ 0.875 ≈ 19.4B` 每个有效元素，尚未计入表头、镜像和分配器开销。16 个 A 槽跨度 384B，也不表示每次查找都从内存读取 384B。

#### 哪种布局少读一条 Cache Line？

假设缓存行 64B，数组首地址按 64B 对齐，查找下标 6（从 0 开始）。以下只计算地址落在哪一行，不推断实际 cache miss 次数。

- **B 命中后读 Value**：`b[6].key` 与 `b[6].value` 的字节偏移分别为 96 和 104，都在偏移 64～127 的同一行。读 Key 时通常就把 Value 一起带进来了。
- **C 命中后读 Value**：`keys[6]` 与 `values[6]` 分别在各自数组的偏移 48，一般涉及两条不同的行。若只做 `contains()`，就无需读 Value 数组。
- **B 和 C 都没有指纹候选**：只检查 Ctrl 就能排除当前组，两者都无需读取完整 Key。若 14 个无关指纹独立均匀，约 89.6% 的组属于这种情况，推导见[第 5 节](#cost)。
- **指纹碰撞多或批量扫描 Key**：C 每条对齐缓存行可放 8 个 Key，B 可放 4 对 K/V。若只用 Key，C 让同样大小的缓存容纳更多 Key，也方便直接用 SIMD 比较整数。命中率低本身不足以证明 C 更快。

#### 大型 OrderState 怎么选？

| 业务访问方式 | 优先测试的布局 | 要验证的成本 |
|---|---|---|
| `OrderId → uint32_t`，命中就读索引 | B，索引与 Key 同槽 | 实际 padding、命中延迟 |
| 只查订单是否存在，偶尔读取大对象 | C，或拆出少量热字段 | C 仍按容量为每个 Value 预留空间，rehash 时可能搬移大对象 |
| `OrderId → 256B OrderState`，跨回调持有对象 | B 存 Handle，独立稳定对象池存订单 | 多一次依赖加载，校验 generation，处理并发回收 |
| 经常全量扫描活跃订单 | 紧凑 Entry 数组加哈希索引 | 删除时维护被移元素的反向索引 |

**区分三个容易混淆的设计**：完全 SoA 用相同下标访问 `keys[i]` 与 `values[i]`。紧凑索引表通过 `entries[buckets[i].index]` 间接访问，Key 和 Value 仍可成对存放。C++23 的 `std::flat_map` 默认用两个 vector 分开存放键和值，按 Key 排序并保持下标对应，Value 本身无需有序。分离 K/V 后，迭代器通常通过引用对或代理对象把二者组合起来，不能假设底层存在一个可取地址的完整 pair 对象。

#### Control Byte 的编码

| 控制字节 | 有符号值 | 含义 | 能否单独证明后续组无目标 |
|---|---:|---|---|
| `0hhhhhhh` | 0…127 | FULL，低七位存 H2 | 否，匹配后还需比较 Key |
| `0x80` | −128 | EMPTY | 当前组候选全部失败后可以 |
| `0xFE` | −2 | DELETED，可复用 | 否 |
| `0xFF` | −1 | SENTINEL，真实布局的边界标记 | 否，也不能插入 |

这些编码让一个字节同时保存状态和指纹。有符号比较 `ctrl >= 0` 识别 FULL，`ctrl < -1` 识别 EMPTY 或 DELETED。SSE2 的 movemask 提取每个字节的符号位。部分 SSSE3 路径还可用 `PSIGNB(x,x)` 识别 EMPTY，因为按字节取负后只有 −128 保留符号位。

### 2.2 H1 决定去哪找，H2 决定哪些 Key 值得读

在 64 位教学模型中用 `start = h & mask`、`h2 = h >> 57`。经典资料也有 `h >> 7` 配 `h & 127` 的写法。具体取位、seed 和二次混合取决于库版本。要求是初始位置分散，而且**落在同一探测区域的不同 Key，其 H2 也要有区分度**。

假设查找的 H2 为 42，起点为 29，教学表有 32 个 Slot。E 表示 EMPTY，D 表示 DELETED。

| 组内偏移 | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 | 14 | 15 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Ctrl | 12 | 76 | **42** | 15 | E | 35 | D | 91 | 26 | **42** | 11 | 72 | 38 | 63 | 5 | E |

1. 广播 42，按字节比较，再做 movemask。候选掩码为 `(1u << 2) | (1u << 9) = 0x0204`。
2. `countr_zero(0x0204) = 2`，比较真实 Slot `(29+2)&31 = 31`。假设指纹碰撞，完整 Key 不等。
3. `m &= m-1` 得到 `0x0200`，偏移 9 对应 Slot **6**。若 Key 相等，直接命中。
4. 两次都失败时，当前组含 E，才可以返回 miss。若只有 D 而无 E，则继续探测。

**面试陷阱**：偏移 4 的 EMPTY 不能跳过偏移 9 的候选。终止条件作用于后续组。按 Slot 逐个终止的逻辑会漏查。和 SIMD 扫描 FIX 分隔符一样，向量负责发现位置，标量只处理置位的候选。

### 2.3 两个边界问题

**跨表尾的 16B load 怎么做？** 教学表在尾部复制开头的 15 个 Ctrl，更新前 15 个位置时同步镜像。这样从 29 开始可以合法加载 16B。只有元数据被复制，真实 Slot 下标仍需环绕。`loadu` 放宽对齐要求，越界读取仍然非法。Abseil 常规大表布局还有 sentinel，典型容量为 2ⁿ−1，不能直接套用教学表的下标公式。

**下一组从哪里开始？** 令 W=16，组起点按 `start + W*i*(i+1)/2` 环绕，增量依次为 16、32、48……。逻辑跨度 128、起点 5 时依次访问 5、21、53、101、37、117、85、69。组可以从非对齐位置开始。在教学模型中，组数为 2 的幂，三角数序列能覆盖所有组。随意改成 `i*i` 则没有相同保证。

<a id="code"></a>
## 3. C++20 手写题（x86 SSE2）

下面是独立可运行的查找练习。调用者传入预计算的 hash，测试人为让不同 Key 的 hash 相同。固定 32 个 Slot、15 个镜像字节，不包含生产容器的对象管理、分配或扩容。保存为 `lookup.cpp` 后执行 `g++ -std=c++20 -O2 -msse2 lookup.cpp && ./a.out`，断言全部通过时无输出。

```cpp
#include <bit>
#include <cassert>
#include <cstdint>
#include <immintrin.h>

int find_slot(const int8_t* ctrl, const uint64_t* keys,
              uint64_t key, uint64_t h) {
    constexpr unsigned N = 32, W = 16, mask = N - 1;
    unsigned pos = h & mask, step = 0;
    auto tag = _mm_set1_epi8(static_cast<char>(h >> 57));
    auto empty = _mm_set1_epi8(-128);
    for (unsigned i = 0; i < N / W; ++i) {
        auto g = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(ctrl + pos));
        unsigned m = _mm_movemask_epi8(_mm_cmpeq_epi8(g, tag));
        while (m) {
            unsigned idx = (pos + std::countr_zero(m)) & mask;
            if (keys[idx] == key) return static_cast<int>(idx);
            m &= m - 1;
        }
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(g, empty))) return -1;
        step += W;
        pos = (pos + step) & mask;
    }
    return -1;
}

int main() {
    int8_t ctrl[32 + 15];
    uint64_t keys[32]{};
    for (auto& x : ctrl) x = -128;
    auto set = [&](unsigned i, int8_t v) {
        ctrl[i] = v;
        if (i < 15) ctrl[32 + i] = v;
    };
    const int8_t group[] = {12,76,42,15,-128,35,-2,91,
                            26,42,11,72,38,63,5,-128};
    for (unsigned i = 0; i < 16; ++i) set((29 + i) & 31, group[i]);
    constexpr uint64_t h = (uint64_t{42} << 57) | 29;
    keys[31] = 101;
    keys[6] = 202;
    assert(find_slot(ctrl, keys, 202, h) == 6);
    assert(find_slot(ctrl, keys, 303, h) == -1);
    set(1, -2);
    set(12, -2);
    set(14, 42);
    keys[14] = 303;
    assert(find_slot(ctrl, keys, 303, h) == 14);
    for (unsigned i = 0; i < 32; ++i) set(i, -2);
    assert(find_slot(ctrl, keys, 303, h) == -1);
}
```

手写时先讲清三个保护条件。镜像必须同步，指纹命中必须核对 Key，没有 EMPTY 时必须保证探测能结束。支持 BMI1 时，编译器可把位操作编译为 TZCNT 和 BLSR，具体指令随目标架构变化。

<a id="erase"></a>
## 4. 插入与删除的正确性

### 4.1 插入时遇到 DELETED，为什么不能直接写？

普通线性探测表中，位置 1…4 依次是 `1, DEL, 17, EMPTY`，且 `home(17)=1`。若直接把 17 插到 DEL，就有两个 17。记录第一个可复用位置，继续排除重复 Key，确认不存在后再构造。SwissTable 对每组先检查指纹候选，再检查 EMPTY。实现可融合定位，也可将找空位延迟到确认 miss 后，减少命中路径的工作。

在原始存储上手写容器时，先用对齐正确的存储和 `std::construct_at` 建立对象，成功后再标记 FULL。删除时销毁对象并同步控制字节、镜像及计数。若搬迁或 Hash 会抛异常，还要定义中途失败的恢复策略。

### 4.2 三种删除规则不能混用

| 算法 | 可以停止的条件 | 删除代价与风险 |
|---|---|---|
| Linear + tombstone | 查找遇到 EMPTY 或完成一圈 | 找到后标 DEL 很便宜，但 miss 变长 |
| Linear + backward shift | 扫描直到原有 EMPTY | 扫描 K 个位置为 O(K)，可能移动其他对象 |
| 标准 Robin Hood + backward shift | 下一格 EMPTY 或 DIB 为 0 | 连续前移并递减 DIB，依赖 Robin Hood 插入规则 |
| SwissTable | 当前组候选耗尽且存在 EMPTY | 局部判断能否标 EMPTY，否则标 DEL |

**反例**：容量 8，`home(k)=k&7`，按 1、9、3、17 的顺序做普通线性插入。

| Index | 1 | 2 | 3 | 4 | 5 |
|---|---:|---:|---:|---:|---|
| 删除前 | 1 | 9 | 3 | 17 | E |
| Home | 1 | 1 | 3 | 1 | |
| 删除 9 后 | 1 | 空洞 | 3 | 17 | E |
| 正确结果 | 1 | 17 | 3 | E | E |

3 在自己的 home，不能移动。**还得继续扫描**，因为 17 的路径经过空洞。普通 Linear Probing 在这里遇到 DIB=0 就停会漏掉 17。

```cpp
// 无墓碑，容量为 2 的幂，至少已有一个 EMPTY。
// hole 已腾空，move_into_hole 同时销毁原位置的对象。
for (size_t cur = (hole + 1) & mask; full(cur); cur = (cur + 1) & mask) {
    size_t home = hash(key_at(cur)) & mask;
    if (((hole - home) & mask) < ((cur - home) & mask)) {
        move_into_hole(hole, cur);
        hole = cur;
    }
}
```

环形距离判断的是 hole 是否位于从 home 到 cur 的半开路径上。若容量 8、home=6、hole=7、cur=0，两个距离为 1 和 2，应搬移。另一种简单办法是取出后续元素逐一重插，若 K 个元素同 home，最坏会重复探测 O(K²) 次。

**Robin Hood 为什么能停？** 若更远的元素当初经过一个 DIB=0 的驻留元素，它会以更大的 DIB 抢占该位置。因此标准无墓碑版本遇到 DIB=0 可以停止后移。查找时若自己的探测距离大于驻留元素的 DIB，也可提前返回 miss。不要声称整个 cluster 的 DIB 单调递增，序列 `0,1,2,1` 完全合法。

### 4.3 SwissTable 如何减少墓碑

对普通大表，删除前数出左右紧邻的连续非 EMPTY 长度 L 和 R，DELETED 也算非 EMPTY。若 `L + 1 + R < W`，所有覆盖该位置的宽 W 窗口原本都含 EMPTY，可直接写 EMPTY。否则保守地写 DELETED。实际源码用两侧的空位掩码及前导、尾随零计数完成判断，小表另有处理。

- W=16，左右各 7 个，连续长度 15，可以写 EMPTY。
- 左 8 右 7，长度 16，存在可能全满的窗口，留下 DELETED。无需证明真有元素溢出。
- 只检查一个对齐组会漏掉跨组窗口。考虑的是**所有覆盖删除位置的探测窗口**。

若 1000 个位置中有 300 个有效元素、650 个墓碑，live load 为 30%，非空比例却达 95%。可用同容量重建或原地整理清理墓碑。原地整理仍会扫描、移动元素，可能产生延迟尖峰。

<a id="cost"></a>
## 5. 性能推导与硬件追问

**为什么指纹用 7 bits？** 一个字节兼顾状态和 128 种指纹。假设对不相关 Key，指纹相对查询值均匀独立，组内有 14 个有效元素，则 miss 的期望假候选数为 `14/128 ≈ 0.109`，完全不比较 Key 的概率为 `(127/128)^14 ≈ 89.6%`。这是单组模型，不能当作整次查找实测值。

**为什么大表能用约 7/8 的增长阈值？** 16 个位置平均有 14 个有效元素，筛选仍只需一次向量比较。若假设槽位独立且没有墓碑，组全满概率约为 `0.875^16 ≈ 11.8%`。真实表的聚簇和探测偏差会改变结果。经典线性探测的平均 miss 近似为 `0.5 × (1 + 1/(1−α)²)`，α=0.875 时为 32.5 个槽，不能直接换算成 SwissTable 的分组访问次数。

**为什么不直接上 AVX-512？** 更宽的组可以减少后续探测，却增加无关候选和跨缓存行的机会。假设 64B 缓存行且起点按字节均匀分布，宽 W 的连续加载跨行概率为 `(W−1)/64`。对齐布局不满足这一模型。还需实测 CPU 指令吞吐量、频率以及真实命中率。

**SIMD 能隐藏 DRAM 延迟吗？** 单次查找通常依赖 hash、Ctrl 地址、候选下标和 Slot 地址。SIMD 并行筛选指纹，无法自动解除这些地址依赖。若一个行情包自带多个独立更新，可交错计算 hash、预取 Ctrl、处理候选，提高 MLP。为了凑 batch 而等待可能恶化单笔订单延迟。

<a id="cpp"></a>
## 6. C++ API 与生命周期陷阱

| 面试追问 | 回答要点 |
|---|---|
| rehash 后还能用旧指针吗？ | `std::unordered_map` 的现存元素引用和指针保持有效，迭代器失效。Abseil flat 的元素可能搬迁，不能沿用旧指针。 |
| 没发生 rehash 就一定安全吗？ | 看实现。Robin Hood 的交换、backward shift、dense 的 swap-and-pop 都可能移动其他元素。 |
| reserve 能保证固定延迟吗？ | 它为预期元素数量准备容量，不能消除冲突、缺页、Value 内部分配或所有清理工作。 |
| 为什么少用 `operator[]` 查订单？ | miss 会插入默认 Value。只读用 find，需要创建才用 try_emplace。 |
| try_emplace 会延迟一切吗？ | 重复 Key 时避免构造 mapped object，但 `try_emplace(id, expensive())` 的参数仍提前求值。 |
| 如何用 string_view 查 string？ | 使用支持透明查找的 hash/equality，跨类型相等必须有相同哈希。持久 Key 若为 view，底层字节必须存活且不被改写。 |
| erase 返回什么？ | Abseil 的单迭代器 erase 返回 void，可用 `m.erase(it++)`。其他容器先查失效规则。 |
| 迭代一定快吗？ | 有空洞的表可能要扫 capacity。全量遍历频繁时比较紧凑 values。 |
| Value 是 atomic 就能并发插入吗？ | Ctrl、元素生命周期和扩容仍需同步。可按线程分片单写，或使用适合的并发容器。 |

**OMS 例子**：若一次回调可能插入新订单，返回后不要盲用回调前拿到的 flat map 元素指针。可按 ID 重新查找，或用 `OrderId → {index, generation}` 加稳定对象池。复用池槽时更新 generation，取用时校验并考虑回绕。并发环境仍需解决回收同步。另一种选择是 `flat_hash_map<Id, unique_ptr<Order>>`，rehash 可移动指针对象，所指订单在未销毁时地址保持稳定，代价是间接访问和对象分配。

<a id="replay"></a>
## 7. HFT 面试收尾：用真实数据选择 Hash 和布局

> I'd replay the actual sequence of order events, including bursts and cancellations. I'd check both probe lengths and the number of full key comparisons. Short probes with many false matches would make me look at fingerprint quality. Then I'd validate the change on different trading days and compare end-to-end tail latency.

**例子**：自制表若直接令 `hash(id)=id`，用低位选桶、高 7 位做 H2，小整数 ID 可以分桶均匀，但 H2 全为零。对连续插入的 ID，hit 可能很快，miss 却要逐个比较组内所有有效 Key。反过来，若 ID 是 256 的倍数，直接掩低 8 位选桶会全部落到同一起点。实际库可能自行混合，先确认进入探测器的最终 hash。

| 观测 | 下一步验证 |
|---|---|
| 访问组数多，假候选少 | H1、聚簇、负载率和墓碑比例 |
| 访问组数少，完整比较多 | 分起始区间看 H2 分布，排除真正命中所需的一次比较 |
| 比较次数少，延迟仍高 | Hash 成本、LLC/dTLB miss、NUMA、Value 间接访问 |
| 长时间撤单后 miss 变慢 | 保持活跃订单量不变，比较清理墓碑前后 |
| p50 稳定，偶发极慢 | 对齐扩容、重整、缺页、调度和突发流量的时间线 |

**实验顺序**

1. 回放同一份脱敏订单事件，保留原始顺序、冷热 Key、撤单、拒单、重复插入和峰值占用。若 ID 的位模式影响实验，脱敏也应保留相应统计特征。
2. 先固定容器换 hash，再固定输入比较不同容器。记录实际容量和内存，避免某一方案只是预留更多空间。校验最终状态及每次查找结果。
3. 分开统计 hit、miss、insert、erase 的 p50/p99/p99.9、最大值与样本数。用独立诊断构建采集组数、候选数、rehash 次数，避免把计数开销混进正式计时。
4. 固定编译配置、CPU affinity 和 NUMA，区分稳态与扩容压力。另选交易日验证，最后复核 gateway 端到端尾延迟。没有测量前不给库排绝对名次。

<a id="questions"></a>
## 8. 面试前遮住答案自测

<details>
<summary>1. 为什么组里有 EMPTY 还要继续比较候选？</summary>

当前窗口里的任何匹配位置都可能是目标。EMPTY 只排除后续窗口。第 2 节中先遇到偏移 4 的 E，目标仍可位于偏移 9。

</details>

<details>
<summary>2. 为什么 Linear Probing 删除时不能看到 DIB=0 就停？</summary>

后续 Key 仍可能依赖空洞。用 1、9、3、17 删除 9 的反例说明，再写出环形距离判断。

</details>

<details>
<summary>3. H1 分布很好，为什么查询仍然慢？</summary>

分组后 H2 可能几乎相同，导致大量完整比较。也可能是工作集超出缓存、Hash 过贵或 Value 需要额外间接访问。分别量组数、假候选数和缓存行为。

</details>

<details>
<summary>4. 如果面试官要求保证最坏情况怎么办？</summary>

平均 O(1) 和 reserve 都不能给出固定时延。先问 ID 范围能否直接寻址。若设计固定最大探测长度，必须同时规定插入失败、溢出表或降级路径，不能在查找时单方面截断导致假 miss。

</details>

<a id="sources"></a>
## 9. 源码阅读顺序

- [Abseil Swiss Tables Design Notes](https://abseil.io/about/design/swisstables) — H1/H2、SIMD 和构造优化。
- [hashtable_control_bytes.h](https://github.com/abseil/abseil-cpp/blob/master/absl/container/internal/hashtable_control_bytes.h) — 搜索 `ctrl_t`、`MaskEmpty`、`Match`。
- [raw_hash_set.h](https://github.com/abseil/abseil-cpp/blob/master/absl/container/internal/raw_hash_set.h) — 搜索 `probe_seq`、`H2`、`cloned`，对照当前版本的探测和边界布局。
- [raw_hash_set.cc](https://github.com/abseil/abseil-cpp/blob/master/absl/container/internal/raw_hash_set.cc) — 搜索 `WasNeverFull`，重点看左右空位掩码。
- [Abseil Containers](https://abseil.io/docs/cpp/guides/container) · [Meta F14](https://engineering.fb.com/2019/04/25/developer-tools/f14/) · [Boost.Unordered](https://www.boost.org/doc/libs/master/libs/unordered/doc/html/unordered/structures.html) · [unordered_dense](https://github.com/martinus/unordered_dense) — 比较地址稳定性、溢出信息和存储布局。

> 库的内部布局和指令路径会随版本、目标 ISA 与编译选项变化。面试时说明所用模型，生产中以项目锁定版本的接口保证及基准结果为准。
