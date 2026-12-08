# HFT Order Book Aggregation：Scalar、SIMD、Sorting Network 与增量聚合

> 面向 FX Liquidity Aggregation、Market Data、SOR 和低延迟 C++ Pricing Engine。重点是如何利用有序性、数据布局、ILP、SIMD 与增量计算，而不是单纯增加向量指令。

相关资料：
- [完整 C++20 / AVX2 示例](../example/order_book_aggregate/order_book_aggregate.cpp)
- [示例 README 与运行方法](../example/order_book_aggregate/README.md)
- [已有 Benchmark 原始结果](../example/order_book_aggregate/benchmark.txt)
- [HFT VWAP SIMD Engineering](HFT_VWAP_SIMD_CN.md)

## 目录

1. 聚合语义与不变量
2. Scalar Baseline：Linear、Unrolled、Heap
3. SIMD K-way Head Merge
4. Dense Price Grid 与 SIMD Across Prices
5. SIMD Across Books / Instruments
6. SIMD Sorting Network
7. SIMD Bitonic Merge 与 Merge Tree
8. Incremental Aggregate 与 Hierarchical Bitmap
9. SIMD Batch Delta Update 与 Bitmap Maintenance
10. 动态价格窗口、内存与并发一致性
11. 复杂度、Benchmark 与性能解释
12. 生产系统设计与优化路线
13. 面试问题与常见陷阱

## 1. 聚合语义与不变量

假设多个独立来源（Exchange / LP）提供 L2 Book，需要形成统一的按价格聚合的深度。Bid 从高到低、Ask 从低到高。

| Book A Bid | Qty | Book B Bid | Qty | Book C Bid | Qty |
|---:|---:|---:|---:|---:|---:|
| 105 | 20 | 106 | 10 | 105 | 15 |
| 103 | 30 | 105 | 40 | 104 | 25 |
| 101 | 50 | 102 | 20 | 101 | 10 |

聚合结果：

| Price | Aggregate Qty |
|---:|---:|
| 106 | 10 |
| 105 | 75 |
| 104 | 25 |
| 103 | 30 |
| 102 | 20 |
| 101 | 60 |

数学定义：Aggregate(p) = sum_b Qty(b,p)。

Top-K 指 K 个**不同的价格**，不是 K 个输入 Level；第 K 个价格也必须合并所有来源的数量。不能先截断 K 个输入记录再去重。

示例使用：

```cpp
#include <immintrin.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

using Px = int32_t;
using Qty = int64_t;
struct Level { Px px; Qty qty; };
constexpr Px invalid = std::numeric_limits<Px>::min();
```

基本 Invariants：

- 输入按价格严格排序，每个来源同一价格只有一个 Level；数量为正，零表示删除或不存在。
- 统一整数 Tick、数量单位及交易方向；保留 INT32_MIN 作为 Bid sentinel（不能是有效价格）。
- 所有 Quantity、Delta 和累计结果在 int64_t 范围内。Ask 可以直接用 min 或经验证后对价格取负，避免溢出及 sentinel 冲突。
- 聚合期间输入保持稳定，增量状态由单 Writer 管理。
- 本文数学聚合假设来源流动性独立且可叠加；共享 Credit、Last Look、LP 重复流动性、客户权限、最小成交量、Full Amount Quote 等可能打破该假设。显示的总量不一定等于可执行量。
- 如果仅需 BBO、Top-K 或指定交易量 VWAP，就不必无条件构造完整 Book。

定义 B = 来源数，D = 单来源最大深度，K = 输出 distinct price 数，A = 实际消费的输入 Level 数，R = Tick Range，W = 向量 Lane 数。

## 2. Scalar Baseline：Linear、Unrolled、Heap

### 2.1 Linear K-way Merge

每个来源维护 cursor，当前未消费的最佳价格放在连续 head array：

```text
Book 0   Book 1   Book 2   Book 3
  105      106      103      106
   |        |        |        |
        find global max = 106
         advance Book 1 & 3
                  |
          output (106, qty sum)
```

每轮：

1. 搜索所有 head 的最佳价格。
2. 找到全部等于该价格的来源。
3. 累加 Quantity，推进对应 cursor。
4. 输出一个 distinct price，直到 K 个或耗尽。

初始化 O(B)，计算 O(BK+A)，只需要 O(B) 状态。对于 4–8 个来源，简单连续扫描可能比 heap 更快，因为 heap 的分支、间接访问与维护开销不能忽略。

### 2.2 Unrolled Search + ILP

固定 8 个来源可显式构造 reduction tree：

```cpp
Px best8(const Px* p) {
    return std::max(
        std::max(std::max(p[0],p[1]),std::max(p[2],p[3])),
        std::max(std::max(p[4],p[5]),std::max(p[6],p[7])));
}
```

相对于串联的 max，逻辑比较深度由 7 降为 3。编译器可能生成 CMOV、分支、SLP vectorization 或其他实现；必须检查 assembly 才能知道是不是纯 Scalar。

随后可把八个 equality 结果打包成 bitmask，再使用 countr_zero + mask & (mask-1) 推进对应来源。对小 Book Count，padding 到八个也可能浪费操作。

### 2.3 Heap K-way Merge

初始化 heap 中各来源最佳价格，每次 pop 最佳值，再 push 对应来源的下一 Level；连续合并相同价格。

用线性 heapify 初始化时 O(B+A log B)（B >= 2；B=1 退化为遍历）。若逐个 push 初始化，最坏为 O(B log B+A log B)。现有示例使用 priority_queue 逐个插入。Heap 适合来源较多、每轮只推进少数来源的场景，但不一定是低延迟首选。

## 3. SIMD K-way Head Merge

### 3.1 Data Layout

```cpp
struct Head8 {
    alignas(32) Px price[8];
    Qty quantity[8];
    std::size_t cursor[8];
};
```

把来自不同地址的 head price 缓存在一个连续数组中。初始化将缺失来源和耗尽来源标成 invalid。Quantity 可以一起缓存，也可在匹配后从源 Book 读取；这是 cache footprint 与间接 load 的取舍。

AVX2 的 256-bit register 容纳 8 个 int32_t。多组 head 可先逐 lane max，再 horizontal reduction。不要直接对分散的 Book head 使用 gather，除非 benchmark 证明有益。

### 3.2 Horizontal Max

```cpp
inline Px hmax8(__m256i v) {
    auto m = _mm_max_epi32(_mm256_castsi256_si128(v),
                          _mm256_extracti128_si256(v,1));
    m = _mm_max_epi32(m,_mm_shuffle_epi32(m,0x4e));
    m = _mm_max_epi32(m,_mm_shuffle_epi32(m,0xb1));
    return _mm_cvtsi128_si32(m);
}
```

示例：

```text
[105 106 103 106 102 104 105 101]
              |
          max halves
[105 106 105 106]
              |
          shuffle/max
              |
             106
```

注意 VPMAXSD 只是逐 Lane 比较，不能直接 horizontal max。Reduction 的实际代价取决于跨 128-bit lane 的 extract、shuffle、端口与指令 latency。

### 3.3 Equality Mask + Scalar Handle

```cpp
inline unsigned matching_heads(__m256i px, Px best) {
    auto eq = _mm256_cmpeq_epi32(px,_mm256_set1_epi32(best));
    return unsigned(_mm256_movemask_ps(_mm256_castsi256_ps(eq)));
}
```

输入 [105,106,103,106,102,104,105,101]，best=106，mask=0x0A，匹配 Lane 1 和 3。cast intrinsic 只是位解释，不转换浮点数。

```cpp
// Before calling, handle best == invalid separately.
template<class Advance>
Qty consume(unsigned mask, Advance&& advance) {
    Qty total = 0;
    while (mask) {
        unsigned i = std::countr_zero(mask);
        mask &= mask-1;
        total += advance(i); // consume current quantity, refresh head
    }
    return total;
}
```

通常可映射到 TZCNT/BSF 与 BLSR 或等价指令；BMI1 是独立 CPU feature，不能只因使用 AVX2 就假定一定生成 BMI1 指令。C++ countr_zero 本身定义良好；这里 mask 非零。

### 3.4 关键路径与优化

```mermaid
flowchart TD
    A[Load head prices] --> B[Horizontal max]
    B --> C[Compare equal and movemask]
    C --> D[Bit scan]
    D --> E[Advance matching cursors]
    E --> F[Load next levels and refresh heads]
    F --> A
```

下一轮 best 依赖上一轮 cursor 更新。因此 SIMD 减少搜索工作，却没有消除 loop-carried dependency。Scalar 部分的地址依赖、分支、head array 的部分 store 后全宽 load（可能产生 store forwarding 问题）同样重要。

进一步实验：
- 固定 B=8 时把 head register 保持在寄存器，使用 mask + blend 更新，而不是每轮重新 load。
- 对 B=16/32 使用多个独立 max accumulator，减少串联 max 深度。
- 同时计算 Bid/Ask 或多个已经就绪的 Instrument，增加 ILP；避免人为等待 batch。
- 对大 B 使用 tournament / loser tree，仅更新变化路径，再和 SIMD scan 比较。

向量操作数量约 O(B + K(ceil(B/W)+log W)+A)，其中 B 初始化和 A 次 cursor 操作仍是 Scalar 工作量；不是理论 W 倍加速。

## 4. Dense Price Grid 与 SIMD Across Prices

### 4.1 把价格变为地址

当价格共用 Tick Size，且活跃价格范围较小：

```text
index = priceTick - baseTick

Price:  101 102 103 104 105 106
Book A:  50   0  30   0  20   0
Book B:   0  20   0   0  40  10
Book C:  10   0   0  25  15   0
Total:   60  20  30  25  75  10
```

每个 Lane 对应一个价格。Book-major layout：qty[book][priceIndex]。

### 4.2 AVX2 4-source grid add

```cpp
void sum4(const Qty* a,const Qty* b,const Qty* c,const Qty* d,
          Qty* out,std::size_t n) {
    std::size_t i=0;
    for (;n-i>=4;i+=4) {
        auto va=_mm256_loadu_si256((const __m256i*)(a+i));
        auto vb=_mm256_loadu_si256((const __m256i*)(b+i));
        auto vc=_mm256_loadu_si256((const __m256i*)(c+i));
        auto vd=_mm256_loadu_si256((const __m256i*)(d+i));
        auto ab=_mm256_add_epi64(va,vb);
        auto cd=_mm256_add_epi64(vc,vd);
        _mm256_storeu_si256((__m256i*)(out+i),_mm256_add_epi64(ab,cd));
    }
    for (;i<n;++i) out[i]=a[i]+b[i]+c[i]+d[i];
}
```

输入/输出不部分重叠，所有和不溢出。AVX2 可容纳 4 个 64-bit Quantity；使用 32-bit 需要明确证明不会溢出。Unaligned load 仍会读取完整 32 bytes；尾部必须安全处理。

优势：
- 独立 Lane、独立迭代，不需要 horizontal reduction、gather/scatter。
- 连续访问、可预取、容易 auto-vectorize。
- A+B 和 C+D 独立，体现 SIMD + ILP。

多个来源可使用四个 accumulator，最后树形相加。比较 price-block outer loop 与 book outer loop：前者减少 total 的反复读写，但大量独立来源可能增加 stream 数量和 TLB/cache 压力；后者访问模式更简单，也可能被编译器向量化。没有通用赢家。

### 4.3 空间成本

仅计算输入数据：

```text
Dense:  B * R * 8 bytes
Sparse: B * D * sizeof(Level)   // 常见 ABI 为 16 bytes
```

B=16、R=1024、D=32 时 Dense=128 KiB，Sparse=8 KiB（不含容器及辅助状态）。Dense 可能计算大量零；应考虑分块 sparse-dense grid、occupied block bitmap、只维护 aggregate dense grid 而保留来源 sparse 状态等混合设计。

全量聚合 O(BR) 标量工作，向量加法数量约 O(B ceil(R/W))，之后还需要输出 Top-K（简单扫描最坏 O(R)）。

## 5. SIMD Across Books / Instruments

### 5.1 Price-major layout：动态 LP eligibility

```text
qty[priceIndex][LP]
              LP0 LP1 LP2 LP3 LP4 LP5 LP6 LP7
Price 105      20  40  15   0  10  20   0   5
Eligible        Y   N   Y   N   Y   Y   N   Y
Filtered       20   0  15   0  10  20   0   5
Aggregate eligible quantity = 70
```

每个 Lane 对应一个 LP。mask 是全零或全一的 64-bit 整数，不是普通的 0/1。

```cpp
inline Qty eligible4(__m256i q,__m256i mask) {
    auto v=_mm256_and_si256(q,mask);
    alignas(32) Qty lanes[4];
    _mm256_store_si256((__m256i*)lanes,v);
    return lanes[0]+lanes[1]+lanes[2]+lanes[3];
}
```

支持客户过滤、venue enabled 状态和来源排除。相较 Across Prices，多了一次 horizontal sum；若所有客户共享相同池，预维护聚合值即可。

二值 mask 不等价于完整 Credit / executable liquidity 逻辑：共享 limit、不同 minimum size、互斥流动性需要其他约束。

### 5.2 Across Instruments

每 Lane 对应独立 Instrument 或 Book，例如 qty[level][instrument] 的 SoA。若各 Lane 处理独立任务，避免 horizontal reduction，通常更容易实现高吞吐。

但不同 Instrument 的 Tick/Price/Depth 可能不同，不能将同一个相对 Level 当作相同绝对价格；独立计算后分别发布。Data layout 转换和 batching wait 必须计入端到端开销。现有 C++ 示例没有独立 across-instrument 实现。

## 6. SIMD Sorting Network

Sorting Network 是固定 Compare-Exchange 网络。比较配对和 stage 不依赖输入，不是特指 Bitonic Sort。

4 个元素升序网络（5 comparators）：

```text
Stage 1: (0,1), (2,3)
Stage 2: (0,2), (1,3)
Stage 3: (1,2)
Input : 7 2 9 4
S1    : 2 7 4 9
S2    : 2 7 4 9
S3    : 2 4 7 9
```

注意这个最小 4-element 网络不是标准 4-element bitonic network；后者有 6 次 comparator。

### 6.1 SIMD Compare-Exchange

对 8 个 int32_t Lane 处理四组相邻比较：

```text
Original: 7 2 9 4 8 1 6 3
Permute : 2 7 4 9 1 8 3 6
Min     : 2 2 4 4 1 1 3 3
Max     : 7 7 9 9 8 8 6 6
Blend   : 2 7 4 9 1 8 3 6
```

```cpp
template<int Dist,int MaxMask>
inline __m256i stage8(__m256i v) {
    auto ix=_mm256_setr_epi32(0^Dist,1^Dist,2^Dist,3^Dist,
                              4^Dist,5^Dist,6^Dist,7^Dist);
    auto p=_mm256_permutevar8x32_epi32(v,ix);
    auto lo=_mm256_min_epi32(v,p);
    auto hi=_mm256_max_epi32(v,p);
    return _mm256_blend_epi32(lo,hi,MaxMask);
}
inline __m256i sort8_ascending(__m256i v) {
    v=stage8<1,0x66>(v);
    v=stage8<2,0x3c>(v);
    v=stage8<1,0x5a>(v);
    v=stage8<4,0xf0>(v);
    v=stage8<2,0xcc>(v);
    return stage8<1,0xaa>(v);
}
```

这里 MaxMask 的 bit=1 表示选择 max。实现降序时可以对每个 stage 的 MaxMask 取 8-bit complement，或者使用下节的 descending MinMask 语义。

| Stage | Partner lane | MaxMask (ascending) |
|---:|---|---|
| 1 | i XOR 1 | 0x66 |
| 2 | i XOR 2 | 0x3C |
| 3 | i XOR 1 | 0x5A |
| 4 | i XOR 4 | 0xF0 |
| 5 | i XOR 2 | 0xCC |
| 6 | i XOR 1 | 0xAA |

核心路径：Permute -> parallel Min/Max -> Blend -> 下一 stage。8 个元素共 6 stages、24 comparators、此直接实现 24 条核心向量指令（不含常量准备、load/store，编译器可选择其他指令）。逻辑指令依赖深度约 18 层，不等于 18 cycles。对同一个 stage 的 Min/Max 可利用 ILP，stage 间仍串行。

对 N=2^k 的 bitonic sort：
- Stage 数 k(k+1)/2。
- Comparator 数 N*k(k+1)/4。
- Work O(N log² N)，parallel depth O(log² N)。

8 元素也存在 19-comparator、6-stage 的非 bitonic 网络；更少 comparator 不必然意味着更少 SIMD shuffle。

### 6.2 Payload 安全：Price + Qty + LP ID

不能独立排序 Price 再忘记原 Quantity 对应关系。特别是 equal price：如果两个 Lane 都选择同一侧 payload，就会复制或丢失记录。

使用 strict compare 生成实际 swap mask。以下是仓库中同一思想的 descending stage（MinMask bit=1 代表此 Lane 要保留较小值）：

```cpp
struct KeysIds { __m256i px, id; };

template<int Dist,int MinMask>
inline KeysIds stage_desc(KeysIds v) {
    auto ix=_mm256_setr_epi32(0^Dist,1^Dist,2^Dist,3^Dist,
                              4^Dist,5^Dist,6^Dist,7^Dist);
    auto p=_mm256_permutevar8x32_epi32(v.px,ix);
    auto id=_mm256_permutevar8x32_epi32(v.id,ix);
    auto gt=_mm256_cmpgt_epi32(v.px,p);
    auto lt=_mm256_cmpgt_epi32(p,v.px);
    auto swap=_mm256_blend_epi32(lt,gt,MinMask);
    return {_mm256_blendv_epi8(v.px,p,swap),
            _mm256_blendv_epi8(v.id,id,swap)};
}
```

同样六个数字 mask，现在代表 MinMask，得到降序。相等时 strict comparison 两侧均不交换，保留两个 payload；这不保证整个网络稳定排序，如果同价 LP 优先级有业务意义，应显式定义 tie-break key。

Qty 是 64-bit，而 8 个 Price 是 32-bit，不能简单把同一个 256-bit mask 用到一个 64-bit Quantity register。示例排序 32-bit source indices，最后物化 Qty。其他选择包括拆两个 Qty vector、使用 AVX-512、packed key（证明位宽与 signed ordering）、仅在需要时按 ID 访问 payload。

### 6.3 应用：Top1 报价汇总

8 个 LP 的单个最佳价格排序，然后相邻同价合并。适合 BBO ladder 或小固定数组，但它不能代替完整 Top-K depth：一个来源的第二 Level 可能优于其他来源的第一 Level。

若只需要最佳价，horizontal max 即可；完整 sort 属于过度计算。若只需要前几个元素，可以考虑 selection / partial sorting network，但同价数量必须完整汇总。

## 7. SIMD Bitonic Merge 与 Merge Tree

Order Book 已经有序，可以利用这个 invariant，不需要完整 sorting network。

### 7.1 两个已排序 Block

```text
A ascending: [101 103 105 107]
B ascending: [102 104 106 108]
Reverse B:   [108 106 104 102]
Combined:    [101 103 105 107 108 106 104 102]
Bitonic merge -> [101 102 103 104 105 106 107 108]
```

```cpp
inline __m256i merge8_ascending(__m256i v) {
    v=stage8<4,0xf0>(v);
    v=stage8<2,0xcc>(v);
    return stage8<1,0xaa>(v);
}
```

与完整排序相比，只需要 3 stages、12 comparators（reverse/pack、payload 与输出处理另计）。

### 7.2 Streaming Merge：超过寄存器宽度

两个降序输入，每次读取 4 个 Level，不足用 invalid 填充：

```text
read A[0..3] and B[0..3]
          |
     bitonic merge8
          |
  high 4        low 4
    |              |
   emit          carry
                   |
   refill 4 from source with better unread head
                   |
            bitonic merge8
                   |
                  ...
```

维持已输出序列有序，carry 是已读取但未输出的剩余 Level。每次选择剩余 head 最优的来源补充，直到输入耗尽后 flush carry。必须单独测试极端不交错、长度不对齐、空输入及相同价格跨 block 等情况。

相同价格的 reducer 需要延迟终止：第 K 个 distinct price 的所有重复项都要被吸收，看到第 K+1 个不同价格才能停止。padding 不能被当作有效记录。

仓库的 merge_two() 用 4+4 block、source index permutation 和 scalar reducer；是教学实现，并非 register-resident zero-copy 最优版本。

### 7.3 Merge Tree

```text
LP0  LP1  LP2  LP3  LP4  LP5  LP6  LP7
  \  /      \  /      \  /      \  /
 Merge      Merge      Merge      Merge
     \      /              \      /
       Merge                 Merge
             \              /
               Root Top-K
```

可以在每个节点合并后仅保留 K 个 distinct prices：若某价格被截断，说明该子树中至少存在 K 个严格更优的不同价格，因此不可能进入根的 Top-K。必须先合并同价 Quantity，再截断。

在每个内部节点最多扫描两个 K-length 已截断输入、叶子可按需消费的实现中，聚合工作量可控制在 O(BK) 量级（固定 block 宽度，且只消费到 K 个 distinct price）；实际示例还有全量 Book copy、动态分配及中间结果物化，不能将此界当作其端到端复杂度。

进一步可缓存中间结果形成 Incremental Merge Tree：单来源更新只重算到根的路径。平衡树上约 log B 个节点，每节点 O(K) 合并成本；如果子树 Top-K 未变化，可以提前停止，但必须保证包括 Quantity 及其他业务 payload 都未变化。

Trade-offs：
- 同层不同节点独立，可利用 ILP；不要默认值得跨线程并行（handoff/cache transfer 可能更贵）。
- 内部缓存额外 O(BK) 空间；全量构建要避免临时 vector allocation。
- 与 K-way head scan 相比，重复合并同一 Level 及 payload movement 可能占主导。

## 8. Incremental Aggregate 与 Hierarchical Bitmap

### 8.1 单 Level 更新

对绝对 Quantity 更新：

```cpp
// Single writer, validated indices, nonnegative quantities.
inline void set_qty(Qty& oldQty,Qty& aggregate,Qty newQty) {
    Qty delta=newQty-oldQty;
    aggregate+=delta;
    oldQty=newQty;
}
```

例如 Book B 在价格 105 的 Quantity 从 40 变成 60，aggregate 从 75 变为 95；其他来源不需要访问。

直接索引 grid 时 O(1)。若来源使用 sparse hash/tree，旧值查询和写入成本另计。Snapshot 或 reset 需要移除旧 contribution，不能直接累加新值。

### 8.2 Occupancy Bitmap

每个 Price Index 对应一个 bit：aggregate qty 非零则置位。Tick Index 随价格升高时，Bid 找最高 set bit，Ask 找最低 set bit。

```cpp
// Bid: highest price bit first. Mask must be nonzero for countl_zero use.
template<class Emit>
void walk_bid_word(uint64_t mask,std::size_t wordIndex,Emit emit) {
    while(mask) {
        unsigned i=63-std::countl_zero(mask);
        mask ^= uint64_t(1)<<i;
        emit(wordIndex*64+i);
    }
}
```

Ask 可使用 countr_zero 和 mask &= mask-1。64 位 bitmap 可视为 SWAR 式并行位操作，不需要 AVX2。

### 8.3 Hierarchical Bitmap

```text
Summary bitmap: marks nonempty words
                |
Occupancy bitmap: one bit per price
                |
Aggregate Quantity array
```

当一个价格的 Quantity 从 0 变非零，或从非零变 0，更新 occupancy bit。当整个 occupancy word 由空变非空或反向变化时，更新 summary bit。零/nonzero 不变时可以跳过 bitmap 写入。

两级 bitmap 可以覆盖很大的网格，仍需扫描 summary words；若 R 极大，可增加层级。固定深度的常见网格上单更新 O(1)；一般 L 层结构最坏 O(L)，其中 L 约 log64 R。Top-K 枚举成本与访问的 summary words、非空 block 和输出 Level 数有关，不能无条件宣称严格 O(K)。

不要把零数量 tombstone 当作有效价格；最后一个不完整 word 的 padding bits 必须为零。

### 8.4 实时发布与 Top-K Dirty Check

单点更新若发生在当前最差输出价格之外，且之前输出内容不受影响，可能无需重新生成 Top-K。若触及输出范围、删除边界价格或出现更优价格，则需要重新扫描或局部修复。若消费者也需要完整深度/VWAP 或版本事件，不能仅根据 Top-K 不变就丢掉更新。

## 9. SIMD Batch Delta Update 与 Bitmap Maintenance

连续 tick snapshot / patch 可以执行：

```text
delta = newSource - oldSource
aggregate += delta
oldSource = newSource
```

```cpp
// Four contiguous independent ticks; all pointers valid for 4 elements.
inline __m256i update4(Qty* oldQty,Qty* agg,const Qty* newQty) {
    auto old=_mm256_loadu_si256((const __m256i*)oldQty);
    auto now=_mm256_loadu_si256((const __m256i*)newQty);
    auto total=_mm256_loadu_si256((const __m256i*)agg);
    auto next=_mm256_add_epi64(total,_mm256_sub_epi64(now,old));
    _mm256_storeu_si256((__m256i*)agg,next);
    _mm256_storeu_si256((__m256i*)oldQty,now);
    return next;
}
```

现有示例 SIMD 更新数量后逐 Lane 刷新 bitmap；实验中这一版比纯 scalar batch 慢。可进一步研究批量 zero/nonzero mask：

```cpp
inline unsigned nonzero4(__m256i qty) {
    auto eq=_mm256_cmpeq_epi64(qty,_mm256_setzero_si256());
    return unsigned(~_mm256_movemask_pd(_mm256_castsi256_pd(eq))) & 0xf;
}
```

用 4-bit occupancy mask 一次更新 bitmap 的对应 4 bits。若起始 index 在 word 最后 3 个位置，需要拆成两个 word；如果按 4-tick alignment 处理，则不会跨 64-bit word。比较旧/新整个 word 是否为零，再维护 summary。此优化是后续设计，尚未加入原 C++ benchmark。

随机多价格更新：AVX2 没有通用 scatter；AVX-512 scatter 也不能解决重复地址的读改写冲突。如果同批包含重复 priceIndex 或同来源重复 absolute update，必须先合并、按顺序处理或用冲突检测并证明语义正确。不能简单 gather/add/scatter。

## 10. 动态价格窗口、内存与并发一致性

### 10.1 Price Range 与窗口

固定 R 的 dense grid 需要处理市场移动：
- 固定绝对索引：简单但可能空间巨大。
- Sliding window：价格越界时移动或重建，注意不丢弃仍有效的 Level。
- Circular window：通过 offset 映射 tick 到 slot，复用 slot 前清空旧状态；维护 generation / absolute tick 防止 alias。
- Paged sparse-dense grid：按 64/256 Tick block 按需分配，内部连续数组 + bitmap；跨 block 访问多一层索引。

用 int64_t 计算 price-base，验证范围后再转换 size_t，避免 signed overflow 或负下标。多来源窗口必须共享同一 tick mapping，重定位时 aggregate、来源贡献、bitmap 同步更新。

### 10.2 Cache 与内存

- 维护连续 head cache，避免在多个 Book 中反复随机寻找头部。
- 分离 hot price/qty 与冷 metadata；SoA 或 AoSoA 的收益取决于实际访问模式。
- 避免热路径动态分配；Merge Tree 使用预分配 scratch buffer。
- 依据 B、D、R、instrument count 评估 L1/L2/LLC/TLB footprint。
- 避免 false sharing 与跨 NUMA access；单写线程对 shard 拥有明确 ownership。
- SIMD alignment 与 cache line alignment 是不同概念；不必为了对齐浪费所有小对象的空间。

### 10.3 Event ordering / consistency

```mermaid
flowchart LR
    A[Source feeds] --> B[Sequence and normalization]
    B --> C[Single-writer book shard]
    C --> D[Aggregate depth and bitmap]
    D --> E[Top-K or VWAP]
    E --> F[Versioned publication]
```

增量维护依赖旧值正确。每来源/partition 的 sequence、snapshot reset、gap recovery、重复事件、乱序事件必须有明确处理。Absolute update 的重复应用在正确版本下通常可幂等；delta update 重复应用可能重复累加。旧 absolute update 也不能覆盖更新版本。

单 Writer 不等于读写并发安全：普通 vector load/store 不是原子一致 snapshot，在 C++ 中并发非原子读写仍可能 data race。可通过 SPSC、immutable snapshot、明确同步的双缓冲/多缓冲与生命周期管理等传递，确保消费者读取的 price/qty/bitmap/version 属于同一逻辑更新。

## 11. 复杂度、Benchmark 与性能解释

| 方案 | 主要工作量 | 瓶颈 |
|---|---|---|
| Flatten + Sort | O(BD log(BD)) | 忽略输入有序性、排序/分配 |
| Linear K-way | O(B+BK+A) | 重复 head 搜索 |
| Heap K-way | O(B+A log B)，需线性 heapify | 分支、heap 维护 |
| SIMD Head Merge | O(B+K(ceil(B/W)+log W)+A) 向量/标量混合 | horizontal reduction、cursor |
| Dense Grid | O(BR) 标量工作 | 空价格、内存带宽 |
| Fixed Sorting Network | 8 lanes: 6 stages | shuffle、payload |
| Top-K Merge Tree | 理想截断 O(BK)，另计初始化/copy | 中间物化、分配 |
| Incremental Grid | 直接索引单点 O(1) | 状态、随机访存 |
| Hierarchical Bitmap | 最坏 O(log64 R) metadata update（可扩展层级） | bitmap cache locality |
| Incremental Merge Tree | 单来源 O(K log B) 理想路径 | 中间缓存、重算 |

### 11.1 已有实验记录

以下数值来自仓库已有 benchmark.txt，而不是本次重新运行。README 记录环境为 Intel Xeon Platinum 8573C、GCC 14.2.0、-O3 -mavx2；128 deterministic snapshots，每组 20,000 timed iterations，D<=32，K=10。均为 mean ns/op。

**R=64：**

| B | Scalar linear | Unrolled 8 | AVX2 heads | Heap | Dense scalar | Dense AVX2 | Merge tree | Incremental + top |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 | 126.0 | 185.3 | 258.5 | 421.3 | 90.6 | 62.7 | 842.2 | 22.1 |
| 8 | 400.7 | 215.2 | 302.1 | 1233.2 | 126.0 | 93.3 | 2202.6 | 28.4 |
| 16 | 947.9 | — | 365.6 | 3686.0 | 185.4 | 172.2 | 3773.6 | 32.7 |
| 32 | 1655.1 | — | 694.7 | 8706.8 | 567.5 | 537.3 | 8801.3 | 21.4 |

**R=1024：**

| B | Scalar linear | Unrolled 8 | AVX2 heads | Heap | Dense scalar | Dense AVX2 | Merge tree | Incremental + top |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 | 104.8 | 161.5 | 237.4 | 178.7 | 1377.0 | 1688.0 | 507.1 | 28.3 |
| 8 | 154.7 | 196.9 | 223.9 | 227.7 | 2992.7 | 3057.4 | 1172.1 | 28.4 |
| 16 | 199.5 | — | 256.6 | 572.1 | 6024.2 | 5477.2 | 3620.2 | 27.8 |
| 32 | 459.7 | — | 306.3 | 1316.9 | 13778.7 | 10870.9 | 6818.3 | 21.5 |

64 contiguous updates + bitmap top：Scalar 131.84 ns，AVX2 168.26 ns，后者耗时约高 27.6%。

### 11.2 解释与限制

- R=64、B=32：AVX2 head merge 相对 linear 约 2.38x；B=4 时反而更慢。Price overlap 高时，每轮可能推进许多来源，分支、mask 处理及 A 都影响结果。
- R=1024、B=32：AVX2 heads 约 1.50x；dense grid 慢很多，符合处理大量空 tick 与更大 working set 的预期，但尚未用硬件计数器验证具体原因。
- Merge Tree 当前包含分配和 Book copy；不能用这组结果否定 allocation-free SIMD merge。
- Incremental 单更新 + Top-K 与全量 rebuild 是不同 workload，不能把比值解释为 SIMD speedup。
- Batch SIMD 后逐 Lane 刷 bitmap，可能抵消向量算术收益；尚未通过隔离实验确认具体瓶颈。
- Dense grid conversion 不在计时内。Scalar 正常优化构建允许 auto-vectorization。未 pin CPU、未 isolation、未报告 p99/p99.9；单次 mean 不足以得出普遍结论。
- 已有 README 记录 2500 randomized tests、256 binary sorting patterns 与 payload checks；Sanitizer 未完成。本次只整理已有数据，不重新编译或测试。

### 11.3 下一轮 Benchmark

同语义对比，并分别测量 full snapshot、single delta、contiguous patch、random batch；控制 B、D、K、R、实际 distinct depth、price overlap、update locality、empty books、cache working set。

```bash
cd example/order_book_aggregate
g++ -std=c++20 -O3 -mavx2 -Wall -Wextra order_book_aggregate.cpp -o aggregate
./aggregate
g++ -std=c++20 -O3 -mavx2 -fno-tree-vectorize -fno-tree-slp-vectorize order_book_aggregate.cpp -o aggregate_no_auto
# Replace CPU with an available dedicated CPU:
taskset -c CPU ./aggregate
perf stat -e cycles,instructions,branches,branch-misses,cache-misses ./aggregate
objdump -d -C aggregate | less
```

计时应避免常量折叠、DCE 和不可控分配；独立比较 initialization、search、payload movement、bitmap、publication。报告 cycles/op、p50、p99、p99.9、throughput；观察 port pressure、L1/L2/LLC miss、TLB、branch miss、store forwarding、AVX frequency effects（依 CPU 而定）。

## 12. 生产系统设计与优化路线

| 场景 | 首选实验 |
|---|---|
| 4 个 LP，只需要 BBO | Unrolled scalar / horizontal max |
| 8–32 LP，稀疏价格、Top-K | Scalar vs SIMD K-way |
| 多来源、少数 head 更新 | Tournament / loser tree |
| 价格密集、范围小，全量重建 | Dense grid + SIMD |
| 高频单 Level update | Incremental aggregate + bitmap |
| 连续 snapshot/patch | SIMD delta + batched bitmap |
| 多个很浅的 LP Book | Sorting network / partial selection |
| 两个已排序深度块 | SIMD bitonic merge |
| 固定 Book 数，局部更新 | Incremental merge tree |
| 不同 LP eligibility | Price-major masked sum / shared pool |
| 多 Instrument 同时就绪 | SIMD across instruments |
| 目标成交量 VWAP | 复用 aggregate prefix、bitmap sweep 或数量/Notional tree |

推荐优化顺序：

1. 明确输出语义、价格范围和流动性可叠加条件。
2. 消除重复计算：incremental、Top-K early termination。
3. 改善 Data Layout 与 cache locality。
4. 缩短 dependency chain，增加 Scalar ILP。
5. 选择 SIMD 维度：prices、sources、independent books。
6. 对完整 pipeline 和 tail latency 实测。

如果实时 FX Pricing 每次只收到某个 LP 的一条变化，优先维护增量状态；若 LP 每次提供小的完整 ladder，且来源有限，allocation-free full recomputation 可能更简单、更稳健。不要在没有实测前认定某个方案永远最快。

## 13. 面试问题与常见陷阱

| 问题 | 要点 |
|---|---|
| 为什么不用 heap？ | 小 B 时连续 head scan 可能更快；复杂度不是 latency |
| 为什么 SIMD max 还需要 shuffle？ | lane-wise max 不等于 horizontal reduction |
| SIMD 是否消除 merge 依赖？ | 不会，下一轮依赖 cursor advance |
| 为什么不 gather 所有 head？ | 不规则访存、cache 和地址计算；连续 head cache 可能更便宜 |
| equal price 如何处理 payload？ | strict swap mask 或确定的 tie-break，不能复制/丢失数量 |
| 为什么用 bitonic merge 而不是 sort？ | 利用输入已有有序性，减少 stage |
| 为什么 intermediate Top-K truncation 安全？ | 被丢弃价格已有 K 个更优 distinct prices |
| 为什么不能对 K 个 source records 截断？ | 同价记录不能算作多个 distinct levels |
| 如何快速跳空价格？ | bitmap + bit scan，必要时 hierarchical summary |
| AVX2 batch 为何可能慢？ | 小工作量、bitmap scalar overhead、store/load、cache |
| Scatter 是否能解决随机 delta？ | 重复 index 的读改写冲突仍需处理 |
| 如何避免重复行情导致总量错误？ | sequence/version、absolute update 与 delta 语义区分 |
| SIMD load 是否能保证线程安全快照？ | 不保证，需 C++ 内存模型与生命周期协议 |

**核心结论：SIMD 是执行层优化，不是聚合算法本身。** 先选择最少工作量的算法，再选择适合 SIMD 的数据布局和依赖结构。固定 small-N 的 SIMD sorting network、连续 dense grid、独立 Book 批计算各有优势；实时高频单点更新通常更值得从 incremental computation 入手。

本文代码为讲解片段，完整可运行示例见上方链接。本次未新增 C++ 实现或重新执行 benchmark；已有实验结论仅适用于所记录的环境和 workload。
