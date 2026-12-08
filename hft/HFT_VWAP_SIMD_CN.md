# HFT VWAP Engineering：Scalar、SIMD 与 Incremental Computation

> 面向 FX e-trading / liquidity aggregation / low-latency pricing。本文的 VWAP 指基于当前可成交深度计算的目标交易量加权均价（depth-weighted executable quote），不是历史成交量加权均价指标。

## 目录

1. [报价语义与基本公式](#1-报价语义与基本公式)
2. [Scalar 基线：一次扫描](#2-scalar-基线一次扫描)
3. [固定 Band：Block Sum 与 ILP](#3-固定-bandblock-sum-与-ilp)
4. [SIMD Prefix Scan](#4-simd-prefix-scan)
5. [SIMD Across Target Bands](#5-simd-across-target-bands)
6. [SIMD Across Instruments / Clients](#6-simd-across-instruments--clients)
7. [预计算权重矩阵与增量更新](#7-预计算权重矩阵与增量更新)
8. [动态深度更新与数据结构](#8-动态深度更新与数据结构)
9. [精度、正确性与生产约束](#9-精度正确性与生产约束)
10. [性能模型、Benchmark 与方案选择](#10-性能模型benchmark-与方案选择)

相关示例：[Order Book Aggregation](../example/order_book_aggregate/README.md)。

## 1. 报价语义与基本公式

首先区分三种输入，不能混用：

| 输入 | 含义 | 10/50/100 的处理方式 |
|---|---|---|
| Marginal price ladder | 每一段额外数量的成交价格 | 加权累积 |
| Cumulative VWAP ladder | 每个累计数量已有平均成交价格 | 直接选择已有 Band；必要时先恢复累计 Notional |
| Full Amount Quote | LP 对指定交易金额给出的独立完整报价 | 按可成交性选择或路由，不能假设可以拆段相加 |

假定 Ask Side 有以下边际价格：

| 累计 Volume | 增量 Quantity | Price | 累计 Notional |
|---:|---:|---:|---:|
| 10 | 10 | 100 | 1000 |
| 20 | 10 | 101 | 2010 |
| 30 | 10 | 102 | 3030 |
| 40 | 10 | 103 | 4060 |
| 50 | 10 | 104 | 5100 |
| 60 | 10 | 105 | 6150 |
| 70 | 10 | 106 | 7210 |
| 80 | 10 | 107 | 8280 |
| 90 | 10 | 108 | 9360 |
| 100 | 10 | 109 | 10450 |

设 Q_i 为累计深度，Q_-1 = 0，P_i 为边际价格，V 为目标交易量：

```text
q_i(V) = max(0, min(V, Q_i) - Q_(i-1))
N(V)   = sum(P_i * q_i(V))
VWAP(V) = N(V) / V
```

完整成交的前提：0 < V <= Q_last。若不满足，返回 insufficient liquidity，而不是将部分成交金额除以目标数量。

| Target Volume | Notional | VWAP |
|---:|---:|---:|
| 10 | 1000 | 100 |
| 50 | 5100 | 102 |
| 100 | 10450 | 104.5 |
| 45（非对齐） | 4580 | 101.777777... |

例如 45 = 40 + 5，最后一段只消耗 5 × 104。

如果每段数量相等且输出恰好对齐边界，则 VWAP 退化为对应前缀价格的算术平均数，消掉 Quantity 乘法。

## 2. Scalar 基线：一次扫描

N 个价格层级，M 个按升序排列的目标。对完整层级只累积一次；目标落在当前层级内部时临时计算部分 Notional，不修改完整层级累计状态。

以下代码及后续片段使用 C++20；共同头文件：

```cpp
#include <immintrin.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <span>
#include <stdexcept>
```

```cpp
// Contract: finite prices; positive, strictly increasing cumulative volumes;
// finite positive targets in nondecreasing order; matching input/output sizes.
// Validate upstream, before entering hot path.
void vwap_sweep(std::span<const double> px,
                std::span<const double> cumulative,
                std::span<const double> targets,
                std::span<double> out)
{
    std::size_t i = 0;
    double prev = 0.0;
    double full = 0.0;
    for (std::size_t j = 0; j < targets.size(); ++j) {
        const double v = targets[j];
        while (i < px.size() && cumulative[i] < v) {
            full += px[i] * (cumulative[i] - prev);
            prev = cumulative[i++];
        }
        out[j] = i == px.size()
            ? std::numeric_limits<double>::quiet_NaN()
            : (full + px[i] * (v - prev)) / v;
    }
}
```

复杂度 O(N+M)，额外空间 O(1)，不含输出。目标有序是关键；无需为每个目标重新扫描。使用累计数量可以直接消掉另一条 Volume Accumulation Chain。

单个 Notional Accumulator 有 loop-carried dependency，但乘法及其他计算可能由 OoO 并行。应先建立这个 baseline，再比较手写 SIMD；小规模问题并不天然适合 SIMD。

## 3. 固定 Band：Block Sum 与 ILP

输入固定为 10,20,...,100，输出固定为 10,50,100。按实际输出边界切分：

```text
A = P0
B = P1 + P2 + P3 + P4
C = P5 + P6 + P7 + P8 + P9

VWAP10  = A
VWAP50  = (A+B) / 5
VWAP100 = (A+B+C) / 10
```

A/B/C 对应 Notional 为 1000、4100、5350。三个子块可以独立计算，不必生成全部十个前缀。

### 3.1 Scalar Addition Tree

```cpp
using Vwap3 = std::array<double, 3>;

inline Vwap3 vwap_scalar_tree(const double* p) {
    const double a = p[0];
    const double b = (p[1]+p[2]) + (p[3]+p[4]);
    const double c = ((p[5]+p[6]) + (p[7]+p[8])) + p[9];
    const double ab = a+b;
    return {a, ab*0.2, (ab+c)*0.1};
}
```

### 3.2 AVX2 Block Sum

```cpp
inline double hsum4(__m256d v) {
    auto lo = _mm256_castpd256_pd128(v);
    auto hi = _mm256_extractf128_pd(v, 1);
    auto s = _mm_add_pd(lo, hi);
    return _mm_cvtsd_f64(_mm_add_sd(s, _mm_unpackhi_pd(s,s)));
}

inline Vwap3 vwap_avx_block(const double* p) {
    const double a = p[0];
    const auto b4 = _mm256_loadu_pd(p+1);
    const auto c4 = _mm256_loadu_pd(p+5);
    const double b = hsum4(b4);
    const double c = hsum4(c4) + p[9];
    const double ab = a+b;
    return {a, ab*0.2, (ab+c)*0.1};
}
```

只读十个价格，不越界。两个 horizontal sum 独立，可利用 ILP；无 gather/scatter，无目标查找。若每段 Quantity 不相等，应先向量化乘法，再对 Notional 分段求和。

固定倒数乘法需要接受与除法可能不同的最后一位舍入。Scalar tree 与 AVX2 的加法结合顺序也不同。

## 4. SIMD Prefix Scan

当同一 Book 被许多 Client 按任意 Volume 查询时，预先生成完整累计 Notional 可能更有意义。

Hillis–Steele inclusive scan：

```text
Input:        a   b     c       d
Shift 1+Add: a   a+b   b+c     c+d
Shift 2+Add: a   a+b   a+b+c   a+b+c+d
```

W lanes 需要 log2(W) 个阶段（W 为 2 的幂）；每阶段还有 shuffle / mask 指令，不能将阶段数直接视为 CPU cycles。

```cpp
inline __m256d prefix4(__m256d v) {
    const auto z = _mm256_setzero_pd();
    auto s = _mm256_permute4x64_pd(v, _MM_SHUFFLE(2,1,0,0));
    v = _mm256_add_pd(v, _mm256_blend_pd(s,z,0x1));
    s = _mm256_permute4x64_pd(v, _MM_SHUFFLE(1,0,0,0));
    return _mm256_add_pd(v, _mm256_blend_pd(s,z,0x3));
}

// qty is incremental volume, not cumulative volume.
// Output length n; no partial vector overread. Input/output do not alias.
void prefix_notional(const double* px, const double* qty,
                     double* out, std::size_t n) {
    std::size_t i = 0;
    double carry = 0.0;
    for (; n-i >= 4; i += 4) {
        auto v = _mm256_mul_pd(_mm256_loadu_pd(px+i),
                               _mm256_loadu_pd(qty+i));
        v = _mm256_add_pd(prefix4(v), _mm256_set1_pd(carry));
        _mm256_storeu_pd(out+i,v);
        carry = _mm_cvtsd_f64(
            _mm256_extractf128_pd(
                _mm256_permute4x64_pd(v,0xff),1));
    }
    for (; i < n; ++i) {
        carry += px[i]*qty[i];
        out[i] = carry;
    }
}
```

跨 128-bit lane 的移动通过 VPERMPD 完成；AVX2 byte shift 并不天然跨 128-bit lane。跨 Register 仍需传递 carry。可将局部 scan 与全局 carry 传播分开以增加 ILP，但会产生更多中间状态。

### 查询任意目标

```cpp
double query_vwap(std::span<const double> px,
                  std::span<const double> cumulative,
                  std::span<const double> notionals,
                  double v) {
    if (!(v > 0.0) || cumulative.empty() ||
        v > cumulative.back())
        return std::numeric_limits<double>::quiet_NaN();

    auto it = std::lower_bound(cumulative.begin(), cumulative.end(), v);
    const auto i = std::size_t(it - cumulative.begin());
    const double prevV = i ? cumulative[i-1] : 0.0;
    const double prevN = i ? notionals[i-1] : 0.0;
    return (prevN + px[i]*(v-prevV))/v;
}
```

预处理 O(N)，任意目标查找 O(log N)，对固定等宽网格可直接定位 O(1)；有序批量目标也可线性扫描。只需要 3 个固定输出时，完整 scan 可能是过度计算。

## 5. SIMD Across Target Bands

每个 lane 表示一个目标 Volume，例如 [10,50,100,70]。每个 Level 的贡献通过 branchless clamp 计算：

```cpp
// All lanes: finite positive target <= cumulative[n-1].
// Return four independent VWAP values.
__m256d vwap_targets4(const double* px, const double* cumulative,
                      std::size_t n, __m256d target) {
    const auto zero = _mm256_setzero_pd();
    auto acc = zero;
    double prev = 0.0;
    for (std::size_t i=0; i<n; ++i) {
        auto hi = _mm256_set1_pd(cumulative[i]);
        auto lo = _mm256_set1_pd(prev);
        auto q = _mm256_max_pd(zero,
            _mm256_sub_pd(_mm256_min_pd(target,hi),lo));
        auto p = _mm256_set1_pd(px[i]);
        acc = _mm256_fmadd_pd(p,q,acc);
        prev = cumulative[i];
    }
    return _mm256_div_pd(acc,target);
}
```

编译需要 -mavx2 -mfma；FMA 是独立 CPU feature。没有 FMA 时用 mul + add。第三个目标之外的 padding lane 可以重复有效目标，最后忽略其结果。

举例：累计区间 40–50 的 Price=104。目标 [10,45,50,100] 得到 q=[0,5,10,10]，Notional 贡献=[0,520,1040,1040]。

优势：任意目标、不需要 horizontal reduction，输入价格可以 broadcast。缺点：重复处理共同前缀；小目标完成后 lane 闲置；acc 存在依赖链。N 个 Level、M 个目标，约 O(N ceil(M/W)) 个向量迭代。Scalar sweep 仍为 O(N+M)。

可以将奇偶 Level 分配给两个 accumulator，最终相加；需要关注浮点结合顺序、寄存器压力和处理尾部的成本。

## 6. SIMD Across Instruments / Clients

与 Across Targets 不同，每个 lane 表示完全独立的 Book 或 Liquidity Pool。固定 10 个等宽 Band 时，可使用 SoA：

```cpp
// px[level][lane]: each lane is an independent book.
using Four = std::array<double,4>;
void vwap_books4(const Four* px, Four* out) {
    auto a = _mm256_loadu_pd(px[0].data());
    auto b = _mm256_add_pd(
        _mm256_add_pd(_mm256_loadu_pd(px[1].data()),_mm256_loadu_pd(px[2].data())),
        _mm256_add_pd(_mm256_loadu_pd(px[3].data()),_mm256_loadu_pd(px[4].data())));
    auto c = _mm256_add_pd(
        _mm256_add_pd(
            _mm256_add_pd(_mm256_loadu_pd(px[5].data()),_mm256_loadu_pd(px[6].data())),
            _mm256_add_pd(_mm256_loadu_pd(px[7].data()),_mm256_loadu_pd(px[8].data()))),
        _mm256_loadu_pd(px[9].data()));
    auto ab = _mm256_add_pd(a,b);
    _mm256_storeu_pd(out[0].data(),a);
    _mm256_storeu_pd(out[1].data(),_mm256_mul_pd(ab,_mm256_set1_pd(0.2)));
    _mm256_storeu_pd(out[2].data(),_mm256_mul_pd(_mm256_add_pd(ab,c),_mm256_set1_pd(0.1)));
}
```

无 horizontal reduction。Lane 之间独立，多个 block 可交错执行以增加 ILP。适用于共享行情触发的多客户报价、同一事件引发的多个 Instrument 重算，或者批量 Replay。

注意 Client 若只是查询同一个 Book 的不同 Volume，应先考虑复用 prefix，而不是复制 Book；不同 LP Eligibility / Credit 可能改变可成交深度，此时必须先获得各自有效的流动性。

不要为了凑齐 SIMD batch 主动延迟单条行情；应把 batching wait、数据转置和发布成本纳入端到端测量。

## 7. 预计算权重矩阵与增量更新

### 7.1 固定输入、输出 Band

固定累计深度时，定义：

```text
q_ij = max(0, min(Q_i, V_j) - Q_(i-1))
w_ij = q_ij / V_j
VWAP_j = sum_i P_i * w_ij
```

每个有效目标的权重和为 1。对十个等宽 Level：

| 输入区间 | w10 | w50 | w100 |
|---|---:|---:|---:|
| 0–10 | 1 | 0.2 | 0.1 |
| 10–20, 20–30, 30–40, 40–50（每行） | 0 | 0.2 | 0.1 |
| 50–60, 60–70, 70–80, 80–90, 90–100（每行） | 0 | 0 | 0.1 |

这就是固定的 matrix-vector multiplication。若按 source level 存放权重，一个 AVX2 register 对应四个目标，无需动态 min/max。

### 7.2 全量 FMA 与增量 FMA

单个边际 Price 变化时：

```text
DeltaP = newP - oldP
VWAP_j' = VWAP_j + DeltaP * w_ij
```

```cpp
struct FixedVwap {
    alignas(32) double w[10][4]{};
    std::array<double,10> prices{};
    __m256d value = _mm256_setzero_pd();

    // All 10 marginal prices finite; 10 equally sized bands.
    void reset(const std::array<double,10>& p) {
        prices = p;
        value = _mm256_setzero_pd();
        for (std::size_t i=0; i<10; ++i) {
            w[i][0] = i==0 ? 1.0 : 0.0;
            w[i][1] = i<5 ? 0.2 : 0.0;
            w[i][2] = 0.1;
            w[i][3] = 0.0;
            value = _mm256_fmadd_pd(_mm256_set1_pd(prices[i]),
                                    _mm256_load_pd(w[i]),value);
        }
    }

    // Contract: i < 10, reset already called, finite new price,
    // fixed volume boundaries and fixed positional identity.
    void update(std::size_t i, double p) {
        const double delta = p-prices[i];
        prices[i] = p;
        value = _mm256_fmadd_pd(_mm256_set1_pd(delta),
                                _mm256_load_pd(w[i]),value);
    }

    Vwap3 get() const {
        alignas(32) double v[4];
        _mm256_store_pd(v,value);
        return {v[0],v[1],v[2]};
    }
};
```

例：20–30 区间从 102 改为 103，VWAP10 不变，VWAP50 增加 0.2，VWAP100 增加 0.1。

复杂度：单点更新 O(ceil(M/W)) 向量操作；权重矩阵 O(NM) 空间。对只有三个目标，Scalar 可只更新受影响的后缀目标，未必比向量 FMA 慢。

更严格的数值方案是维护整数 Notional（权重使用实际成交量 q_ij 而非浮点比例），发布时再除以 V。等宽整数价格可直接维护三个累计价格和。完整重算时可用多个独立 accumulator；对固定稀疏权重应比较 Block Sum，避免对零权重做无意义乘法。

### 7.3 不变量与失效条件

- 固定 Volume 网格、固定输出目标、价格位置语义稳定。
- 当 Level 被插入、移除、重新排序或 Quantity 改变时，后续累计深度可能改变，预计算权重可能不再有效。
- 如果上游每次发送完整 ladder，应先比较直接全量计算与逐 Level diff；不要假设增量一定更便宜。
- 更新中存在 NaN/Inf、溢出、invalid quote 等状态时不能直接依赖零权重屏蔽（0 × NaN 仍可能是 NaN）。
- 增量累积会漂移；定期或在偏差阈值触发时从权威状态重建，并确保重建与发布的版本一致。

## 8. 动态深度更新与数据结构

真实 aggregated price book 中，数量更新不仅改变 Notional，还可能改变目标 Volume 的截止 Price。固定权重公式不能直接套用。

### 8.1 Fenwick Tree / Segment Tree

价格 Tick 固定索引，Ask 按升序，Bid 按降序组织。维护两个聚合量：

```text
Q[node] = sum(qty)
N[node] = sum(price * qty)

update(priceIndex, newQty):
    deltaQ = newQty - oldQty
    deltaN = price * deltaQ
    update both trees
```

查询目标 V：通过累计数量的 order-statistic search，定位第一个累计数量 >= V 的 Level，取得其之前的累计 Q、N，再补部分成交。

时间复杂度：更新 O(log R)，单目标查询 O(log R)，R 为 Tick Range。Fenwick prefix lower-bound 要求非负数量；Segment Tree 可以一次下降同时累积 Q/N。

与 Dense Grid + Bitmap 的取舍：

| 方案 | 单点更新 | VWAP Query | 适用 |
|---|---|---|---|
| Sparse sorted traversal | 依结构而定 | O(实际消耗 Level 数) | 浅 Book / 少量目标 |
| Dense Grid + Bitmap | 通常 O(1) | 跳过空价格，按有效层扫描 | Tick 范围有限 |
| Fenwick / Segment Tree | O(log R) | O(log R) 每目标 | 深 Book、多目标、不频繁重定位 |
| Fixed weights | O(M) 标量或 O(ceil(M/W)) 向量 | O(M) 输出 | Volume 边界固定 |

树的随机访问、地址依赖和 cache footprint 可能使其在浅 Book 中输给简单 scan。SIMD 可用于批量更新连续数量、重建树的某些层级，或跨多个独立 Book 的查询；单次树下降本身通常存在分支和依赖链。

### 8.2 Pipeline 与一致性

```text
LP / Exchange Feed
    -> Normalization / Validity / Eligibility
    -> Aggregated Executable Depth
    -> VWAP / Volume Band Pricing
    -> Spread / Markup / Risk Rules
    -> Versioned Publication
```

单 Writer 拥有 Book 与 VWAP 状态；在一个逻辑事件完成后再发布一致的 snapshot。消费者不得看到新 Quantity 配旧 Notional 或新价格配旧权重。跨线程可以通过 SPSC 消息、不可变版本或明确同步的 snapshot 机制传递；不要把普通 SIMD load/store 当成原子 snapshot。

## 9. 精度、正确性与生产约束

| 项目 | 要求 |
|---|---|
| Price / Volume unit | 明确 fixed-point scale、base/quote currency 与最小可成交单位 |
| 方向 | Bid 从高价消耗，Ask 从低价消耗 |
| 缺流动性 | 显式 invalid / partial-fill 状态，禁止无条件发布 |
| LP eligibility | Credit、Last Look、minimum size、stale quote 等独立判断 |
| 价格舍入 | 按业务 Tick rounding policy，Bid/Ask 可能不同 |
| 浮点 | FMA、reassociation、倒数乘法改变 rounding；避免盲目 -ffast-math |
| 整数 | 证明 price*qty 和累计和不溢出；必要时 scalar __int128 或 checked arithmetic |
| SIMD 整数乘法 | AVX2 没有通用 4-lane 64×64→64 整数乘法指令；VPMULDQ 只对特定 32-bit lane 乘出 64-bit |
| SIMD 尾部 | 不越界读取，正确初始化 padding lane |
| CPU feature | AVX2 与 FMA 分别检查；异构部署需 runtime dispatch |

如果价格具有很大的共同基准 P_ref，可以计算 residual：

```text
VWAP = P_ref + sum((P_i - P_ref) * q_i(V)) / V
```

这有时能改善浮点条件或整数乘积范围，但需要验证实际单位和误差；不能代替溢出证明。

建议 correctness tests：

- 示例 10/50/100，非对齐 45，以及 target 恰好位于边界。
- 空 Book、目标为 0、超过总深度、重复目标、不同 Band 宽度。
- NaN/Inf、负价格（业务允许时）、大数、极小 tick、整数溢出边界。
- 随机 Book 与高精度或整数 reference 对照。
- 多次 Price 更新后，增量结果对照 full recomputation。
- Quantity 或 Band 配置变化后重建权重。
- Bid / Ask、LP 不可成交以及版本一致性测试。

浮点比较应定义绝对/相对误差和业务 tick rounding 允许范围；不能只用任意 epsilon 判断报价是否正确。

## 10. 性能模型、Benchmark 与方案选择

N = Level 数量，M = Target 数量，W = SIMD lane 数量（AVX2 double 为 4）。

| 方案 | 工作量 | 关键依赖 / 成本 |
|---|---|---|
| Scalar sweep | O(N+M) | 累计 Notional chain |
| Scalar addition tree | 固定 10/50/100：少量独立加法 | 低 shuffle 成本 |
| SIMD block sum | O(N/W) 向量归约及 block carry | Horizontal reduction |
| SIMD prefix scan | O(N/W × log W) 向量阶段 | Shuffle、跨 block carry、store |
| SIMD across targets | O(N ceil(M/W)) | 重复公共前缀、FMA chain |
| SIMD across books | 每 W 个 Book 一次向量计算 | SoA / batching 成本 |
| Precomputed weights | O(N ceil(M/W)) | 权重 load、FMA chain |
| Incremental weights | 单 Level O(ceil(M/W)) | 状态更新、精度漂移 |

以上是操作数量模型，而非实际 CPU cycles 或 latency 保证；固定 block 的边界及 tail 会增加成本。

### Benchmark 设计

对比同一语义的 full snapshot 计算：Scalar sweep、Scalar tree、AVX2 block sum、prefix scan + query、across targets、预计算权重 FMA。

另行比较相同更新流：single price update + publication、batch update + publication、full recomputation。不要把增量更新与全量重算的时间直接当作 SIMD speedup。

输入维度：
- N=10/32/64/256，M=3/4/8/16，等宽与不等宽；
- 对齐与非对齐目标，Book 稀疏程度，目标分布；
- 单 Instrument 与批量 Instrument，Price-only 与 Quantity-change；
- L1-hot / LLC / cold，随机更新与真实 Replay 数据。

测量建议（Linux x86-64）：

```bash
g++ -std=c++20 -O3 -mavx2 -mfma ...
# GCC: compare strict scalar build as well
g++ -std=c++20 -O3 -mavx2 -mfma -fno-tree-vectorize -fno-tree-slp-vectorize ...
# replace CPU with an available isolated CPU
taskset -c CPU ./vwap_bench
perf stat -e cycles,instructions,branches,branch-misses,cache-misses ./vwap_bench
```

检查 assembly，防止 compiler constant folding、dead-code elimination 和意外 auto-vectorization；隔离 CPU，记录频率及 AVX power/frequency effects（依微架构而定）。计时循环使用可观察输出和变化输入，分别报告 p50/p99/p99.9、throughput、cycles/op；不要仅凭 mean 判断 hot path。

### 决策总结

| 需求 | 首选实验 |
|---|---|
| 固定 10→50→100，全量报价 | Scalar addition tree vs AVX2 block sum |
| 任意少量且有序目标 | Scalar sweep |
| 一个 Book 服务大量重复查询 | Prefix cache + indexed lookup |
| 多个不同 Book 一起计算 | SIMD across books |
| 固定网格，单个 marginal price 更新 | Incremental Notional / weight + FMA |
| 动态深度及大量目标 | Fenwick / Segment Tree vs Bitmap traversal |

**先消除重复计算，再选择 SIMD 维度。** 对十个等宽 Level、三个固定目标，分段前缀复用通常比完整 SIMD scan 更自然；对于独立 Book 批处理，SIMD across books 避免 horizontal reduction；对于稳定网格的单点变化，incremental computation 可以避免重新遍历 Book。

本文代码为教学片段，并非独立编译单元；本次文档整理未对这些 VWAP 片段实际编译或 Benchmark。算法推导与示例经过逻辑核对，具体性能优劣仍需实测。
