# 前缀和、树状数组、线段树与默克尔树

> 修改一条记录时，哪些缓存会失效？回答一次查询时，最少要读哪些缓存？用这两个问题可以把四种结构放在一起推导。

[选型](#0-选型) · [Prefix Sum](#1-prefix-sum) · [Fenwick Tree](#2-fenwick-tree) · [Segment Tree](#3-segment-tree) · [My Calendar](#4-my-calendar) · [Merkle Tree](#5-merkle-tree) · [运行示例](#6-运行示例) · [面试速查](#7-面试速查)

## 0 选型

| 需求 | 首选结构 | 一次查询或验证 | 单点修改后维护 |
|---|---|---|---|
| 数据固定，频繁查任意区间和 | 前缀和 Prefix Sum | O(1) | 最坏 O(n) |
| 频繁增加或减少单点数值，查区间和 | 树状数组 Fenwick Tree / BIT | O(log n) | O(log n) |
| 需要区间最大值、GCD，或多个字段一起合并 | 线段树 Segment Tree | O(log n)，整段 O(1) | O(log n) |
| 整段增加，查区间和或最大值 | Lazy Segment Tree | O(log n) | 单点、整段更新均为 O(log n) |
| 给定可信根，验证某条记录在指定位置 | 默克尔树 Merkle Tree | O(log n) 个兄弟摘要 | 固定位置重算根 O(log n) |

表中假设节点合并、单条记录的处理成本为常数，树高为 O(log n)，已经缓存中间节点。上述稠密结构均可 O(n) 建立，空间 O(n)。只追加日志的 Merkle Tree 通常禁止修改历史，表中列的是重新计算的代价。

### 用同一组数据手算

数组下标从 0 开始，查询统一用**左闭右开**的 `[l,r)`。`prefix(r)` 表示前 r 个元素之和，`prefix(0) = 0`。

| 下标 i | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| a[i] | 2 | 5 | 1 | 3 | 4 | 7 | 6 | 8 |

先查 `[2,7)`，再把 `a[2]` 从 1 改成 100，即 `delta = +99`。原区间和为 `1 + 3 + 4 + 7 + 6 = 21`，修改后为 **120**。全数组和从 36 变成 135。

| 结构 | 查询读取什么 | 改动 a[2] 影响什么 |
|---|---|---|
| 前缀和 | `P[7] - P[2]` | `P[3]` 到 `P[8]` 共 6 个值 |
| Fenwick | `B[7] + B[6] + B[4] - B[2]` | `B[3]、B[4]、B[8]` 共 3 个值 |
| 求和线段树 | `[2,4) + [4,6) + [6,7)` | `[2,3) → [2,4) → [0,4) → [0,8)` |
| Merkle Tree | 验证下标 2，用 `[3,4)、[0,2)、[4,8)` 的摘要 | 与上行相同的路径，重算的是摘要 |

前三行回答“这段的和是多少”。最后一行回答“这条记录与指定版本的根一致吗”。只知道 Merkle Root 无法恢复区间和。

### 代码约定

全文的 `cpp` 代码块按顺序拼接成一个可运行的 C++20 文件，[第 6 节](#6-运行示例)给出提取命令和断言。只有 Merkle 示例依赖 OpenSSL。假设下标、容量、计数、所有中间算术结果均可表示，`assert` 只检查示例的调用前提。

```cpp
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using i64 = std::int64_t;
using std::size_t;
```

## 1 Prefix Sum

**不变量**　`P[r] = sum(0,r)`。构建时每次多纳入一个元素，`P[i+1] = P[i] + a[i]`。

| r | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| P[r] | 0 | 2 | 7 | 8 | 11 | 15 | 22 | 28 | 36 |

`P[7]` 中包含目标区间左侧的两个数。减去 `P[2]` 就得到 `28 - 7 = 21`。修改 `a[p]` 后，每个 `r > p` 的前缀都包含这个元素，需要修正 n − p 个值。尾部修改很便宜，头部修改最贵。

```cpp
class PrefixSum {
    std::vector<i64> p_;
public:
    explicit PrefixSum(const std::vector<i64>& a) : p_(a.size() + 1) {
        for (size_t i = 0; i < a.size(); ++i)
            p_[i + 1] = p_[i] + a[i];
    }

    i64 sum(size_t l, size_t r) const {
        assert(l <= r && r < p_.size());
        return p_[r] - p_[l];
    }
};
```

### 为什么前缀最大值不够

`[10, 2, 5]` 和 `[10, 2, 9]` 的前缀最大值都为 `[10, 10, 10]`，但 `[1,3)` 的最大值分别是 5 和 9。即使保留**所有**前缀最大值，仍然无法区分这两种情况。

求和可用减法消去左侧前缀，XOR 用再次异或消去。更一般地，群（group）提供逆元。若运算顺序有意义，`P[r] = P[l] ⊗ Q` 对应 `Q = inverse(P[l]) ⊗ P[r]`。有逆元是一项充分条件。

### 把更新变成两个端点

对于初始全零的数组，将 `[l,r)` 增加 d，可以对差分数组做 `D[l] += d`、`D[r] -= d`。分配 n+1 个槽位就能容纳 `r = n`。随后 `a[t] = D[0] + … + D[t]`。适合先批量更新、最后扫描一次。若更新和单点查询交替发生，可以用下一节的 BIT 维护 D。

## 2 Fenwick Tree

Fenwick Tree 又叫 Binary Indexed Tree。它让每个右端点只保存一个长度由下标决定的区间。外部区间仍用 `[l,r)`，内部槽位 `B[1..n]` 从 1 开始，`B[0]` 留空。

### 2.1 lowbit 决定覆盖长度

对正整数 i，`lowbit(i) = i & -i` 提取最低的置位。比如 `12 = 1100₂`，最低的 1 代表 4，所以 `lowbit(12) = 4`。代码使用无符号类型，负号按模运算定义。

**不变量**　`B[i] = sum(i-lowbit(i), i)`。这里 i 是外部区间的右端点，因此无需在公式里再加 1。

| i | 二进制 | lowbit | 对应 a 的区间 | B[i] |
|---:|---|---:|---|---:|
| 1 | 0001 | 1 | [0,1) | 2 |
| 2 | 0010 | 2 | [0,2) | 7 |
| 3 | 0011 | 1 | [2,3) | 1 |
| 4 | 0100 | 4 | [0,4) | 11 |
| 5 | 0101 | 1 | [4,5) | 4 |
| 6 | 0110 | 2 | [4,6) | 11 |
| 7 | 0111 | 1 | [6,7) | 6 |
| 8 | 1000 | 8 | [0,8) | 36 |

### 2.2 两条路径为什么一减一加

**查前缀**。刚读完 `B[i]`，最右边的 `lowbit(i)` 个元素已经算过。剩余前缀的右端点就是 `i - lowbit(i)`，等价于 `i & (i-1)`。每次清除一个 1，查前 r 个元素恰好读 `popcount(r)` 个节点。

| 查询 | 访问顺序 | 取出的区间 | 结果 |
|---|---|---|---:|
| prefix(7) | 7 → 6 → 4 → 0 | [6,7)、[4,6)、[0,4) | 6 + 11 + 11 = 28 |
| prefix(2) | 2 → 0 | [0,2) | 7 |
| sum(2,7) | 两个前缀相减 | [2,7) | 21 |

**改单点**。外部位置 p 从 `i = p+1` 开始。令 `k = lowbit(i)`，i 是 k 的奇数倍，所以 `i+k` 是 2k 的倍数。以 `i+k` 结尾的块至少长 2k，必定包含当前块。中间的端点 `i+d`（0 < d < k）满足 `lowbit(i+d) = lowbit(d) ≤ d`，其块从 i 或更右边开始，覆盖不到原位置。于是 `i+k` 正好是下一个需要修改的端点。

```mermaid
flowchart TD
    R["B8 · [0,8)"] --> A["B4 · [0,4)"]
    R --> B["B6 · [4,6)"]
    R --> C["B7 · [6,7)"]
    A --> D["B2 · [0,2)"]
    A --> E["B3 · [2,3)"]
    B --> F["B5 · [4,5)"]
    D --> G["B1 · [0,1)"]
    classDef changed fill:#fef3c7,stroke:#b45309,color:#78350f
    class R,A,E changed
```

图中从父到子画出了包含关系。沿高亮路径自下往上，`a[2] += 99` 更新 `B[3] → B[4] → B[8]`，新值依次为 100、110、135。查询走的是另一条路径。**更新若从内部下标 0 开始，lowbit(0) 为 0，循环不会前进。**

### 2.3 线性建树与前缀查找

建树时按 i 递增处理，先收齐更小节点的贡献，补上 `a[i-1]`，然后只向直接父节点转交一次。每个槽位最多转交一次，总计 O(n)。逐个调用 `add` 则需 O(n log n)。

```cpp
class Fenwick {
    std::vector<i64> b_;

    static constexpr size_t lowbit(size_t x) { return x & -x; }

public:
    explicit Fenwick(const std::vector<i64>& a) : b_(a.size() + 1) {
        for (size_t i = 1; i < b_.size(); ++i) {
            b_[i] += a[i - 1];
            size_t parent = i + lowbit(i);
            if (parent < b_.size()) b_[parent] += b_[i];
        }
    }

    void add(size_t p, i64 delta) {
        assert(p < b_.size() - 1);
        for (size_t i = p + 1; i < b_.size(); i += lowbit(i))
            b_[i] += delta;
    }

    i64 prefix(size_t r) const {
        assert(r < b_.size());
        i64 result = 0;
        for (size_t i = r; i > 0; i &= i - 1) result += b_[i];
        return result;
    }

    i64 sum(size_t l, size_t r) const {
        assert(l <= r);
        return prefix(r) - prefix(l);
    }

    void set(size_t p, i64 value) {
        add(p, value - sum(p, p + 1));
    }

    // All values >= 0, target > 0. Return n if the target is unreachable.
    size_t firstAtLeast(i64 target) const {
        assert(target > 0);
        size_t n = b_.size() - 1, pos = 0;
        for (size_t step = std::bit_floor(n); step; step >>= 1) {
            size_t next = pos + step;
            if (next <= n && b_[next] < target) {
                target -= b_[next];
                pos = next;
            }
        }
        return pos; // Number of skipped elements = 0-based answer.
    }
};
```

### 2.4 两棵 BIT 为什么能处理区间加与区间和

对长度 n 的初始全零数组，给 `[l,r)` 加 d，对差分做两次点更新。若同时维护 `D[j]` 和 `j × D[j]` 的前缀和，就能直接求原数组前 r 项之和。

在前 r 项里，差分 `D[j]` 恰好贡献 `r-j` 次。因此

```text
S(r)     = Σ(j < r) (r-j) × D[j]
         = r × bitD.prefix(r) - bitJD.prefix(r)
sum(l,r) = S(r) - S(l)
```

两棵树都开 n+1 个位置。在端点 j 改变差分 v 时，分别加 v 和 `j × v`。C++ 中若 j 是 `size_t` 且 v 可为负，应先在检查范围后把 j 转成有符号宽整数再乘。每次操作 O(log n)。

### 2.5 订单簿例子

卖一到卖五的数量为 `[10,20,15,30,25]`，价格按 tick 递增。买入 50，累计量为 `[10,30,45,75,100]`，所以 `firstAtLeast(50)` 返回下标 3。前三档全部成交，第四档只取 5。

`firstAtLeast` 从最高位向下试探，每次跳过仍然不足的整块。这是 O(log n) 的二进制提升（binary lifting）。在外层二分、内层每次调用 `prefix` 则是 O(log² n)。用 `< target` 保留恰好达标的第一档，零数量档也能处理。

用第二棵 BIT 维护 `priceTicks × quantity`，把前面整档的金额加上边界档的实际成交金额，再除以实际成交量即可算 VWAP。先检查总量，金额乘积要有足够位宽。撤单可传入负增量，只要最终各档数量仍非负。差分数组可能含负值，不满足这里要求的前缀单调性。

## 3 Segment Tree

### 3.1 选哪些区间保存

每个节点代表一个区间。`[l,r)` 分为互不重叠的 `[l,m)` 与 `[m,r)`，满足 `l < m < r`。父节点的摘要由两侧按顺序合并。

```mermaid
flowchart TD
    R["[0,8) · 36"] --> A["[0,4) · 11"]
    R --> B["[4,8) · 25"]
    A --> C["[0,2) · 7"]
    A --> D["[2,4) · 4"]
    B --> E["[4,6) · 11"]
    B --> F["[6,8) · 14"]
    F --> G["[6,7) · 6"]
    F --> H["[7,8) · 8"]
    classDef take fill:#dcfce7,stroke:#15803d,color:#14532d
    class D,E,G take
```

**查询 `[2,7)`**。上图只展开用到的叶子。完全不相交就跳过，完全覆盖就取缓存，部分覆盖才向下。高亮的三段恰好拼出 `4 + 11 + 6 = 21`。每层最多两个节点被查询边界切开，只有它们继续分裂，因此访问总量为 O(log n)。

**单点赋值**。`a[2] = 100` 时，叶子及三层祖先的统计值依次变为 100、103、110、135。每层根据孩子重新计算父节点，称为 `pull` 或 push up。

**与 BIT 的关系**。当 n 是 2 的幂，完整对半划分后，只取根和所有左孩子，区间恰好与 BIT 一致。比如 `[2,4)` 作为右孩子没有直接保存在 BIT 中，但 `B[4] - B[2] = 4`。n 非 2 的幂时，可以想象先补齐再去掉右端点超过 n 的 BIT 块。

### 3.2 mid、树高与空间是三个问题

| 问题 | 结论 |
|---|---|
| 一定要取中点吗 | 划分可以用别的内部点。取 `l + (r-l)/2` 让每次较大子区间也至多为原长的一半向上取整，树高有保证。按到达端点切分可能退化成链。 |
| n 必须是 2 的幂吗 | 不需要。`[0,5)` 可分为 `[0,2)` 与 `[2,5)`。固定整数域 `[0,10⁹)` 递归到单位区间最多走 30 条边。 |
| 为什么常说 4n | n 个叶子的满分支二叉树有 2n−1 个实际节点。堆式编号会留空洞，递归实现常用 4n 个槽位。 |
| 迭代实现如何存 | 下面补齐到 `S = bit_ceil(max(1,n))`，以单位元填空，开 2S 个槽位。也有无需补齐的 2n 布局，根及区间顺序的解释要重新核对。 |
| 坐标很大怎么办 | 端点预先已知可压缩。只关心先后顺序可用排名，计算实际覆盖长度要保留相邻坐标的差。在线端点可在固定值域内动态开点。 |

### 3.3 通用模板需要什么性质

把区间拆成多段再合并，要求结合律 `merge(merge(a,b),c) = merge(a,merge(b,c))`。再提供空区间的单位元 e，就得到幺半群（monoid）。合并顺序可以有意义，不要求交换律。

| 聚合 | 合并 | 单位元 | 易错点 |
|---|---|---|---|
| Sum | 加法 | 0 | 整数溢出，浮点加法受顺序影响 |
| Max | 较大值 | 类型最小值 | 全负数组不能用 0 |
| Min | 较小值 | 类型最大值 | 空区间的含义要先约定 |
| 非负整数 GCD | 最大公约数 | 0 | 两个前缀 GCD 通常无法消去公共部分 |
| 字符串拼接 | 左串接右串 | 空串 | 顺序不可颠倒，复制成本随长度增长 |
| 差分的最大前缀 | 维护 `sum, best` | `{0,0}` | 允许空前缀，详见下一节 |

```cpp
template<class T, class Merge>
class SegTree {
    size_t n_, base_;
    T id_;
    Merge merge_;
    std::vector<T> t_;

    void pull(size_t i) { t_[i] = merge_(t_[2*i], t_[2*i+1]); }

public:
    SegTree(const std::vector<T>& a, T identity, Merge merge)
        : n_(a.size()), base_(std::bit_ceil(std::max(size_t{1}, n_))),
          id_(identity), merge_(merge), t_(2 * base_, id_) {
        std::copy(a.begin(), a.end(), t_.begin() + base_);
        for (size_t i = base_ - 1; i > 0; --i) pull(i);
    }

    void set(size_t p, const T& value) {
        assert(p < n_);
        p += base_;
        t_[p] = value;
        while (p > 1) {
            p /= 2;
            pull(p);
        }
    }

    T query(size_t l, size_t r) const {
        assert(l <= r && r <= n_);
        T left = id_, right = id_;
        for (l += base_, r += base_; l < r; l /= 2, r /= 2) {
            if (l & 1) left = merge_(left, t_[l++]);
            if (r & 1) right = merge_(t_[--r], right);
        }
        return merge_(left, right);
    }

    T all() const { return t_[1]; }
};
```

为什么有两个累加器？左边界拿到的块从左到右，追加到 `left`。右边界先拿到靠右的块，下一块要放在已有 `right` **前面**。求和时写反很难察觉，字符串拼接或最大前缀和能暴露顺序错误。

### 3.4 Lazy 在推迟什么

以 `[0,8)` 整段加 10 为例，根的和从 36 变为 116，最大值从 8 变为 18。仅靠旧摘要和长度就能算出新摘要。**当前节点已经正确，推迟的是向孩子传递更新。**

| 阶段 | 区间加 d、区间求和 | 区间加 d、区间最大值 |
|---|---|---|
| 完全覆盖时 apply | `sum += d * (r-l)` | `mx += d` |
| 记录待下传操作 | `lazy += d` | `lazy += d` |
| 部分覆盖时 push | 对两个孩子分别 apply，清空父标记 | 同左 |
| 部分更新返回时 pull | `sum = L.sum + R.sum` | `mx = max(L.mx,R.mx)` |

并非所有操作都能直接套用。同一段先赋值 5 再加 2，结果是 7。先加 2 再赋值 5，结果是 5。标记必须按时间顺序组合。赋值为 0 也是有效更新，可用 `optional` 区分“没有赋值标记”和“赋值为 0”。

## 4 My Calendar

一个会议占用 `[start,end)`。`[0,5)` 和 `[5,7)` 可相邻使用同一间会议室。记时刻 t 的活跃会议数为 `count[t]`。

| 题目 | 决策条件 | 可选实现 |
|---|---|---|
| [729 · My Calendar I](https://leetcode.com/problems/my-calendar-i/) | 区间原最大值小于 1 才接受 | 已有会议互不重叠，用有序表查前驱和后继即可 |
| [731 · My Calendar II](https://leetcode.com/problems/my-calendar-ii/) | 区间原最大值小于 2 才接受 | 先只读查询，再决定是否更新 |
| [732 · My Calendar III](https://leetcode.com/problems/my-calendar-iii/) | 每次都接受，返回全局最大值 | 动态线段树，或差分加最大前缀和 |

### 4.1 直接维护 count，动态开点

只在访问到相交区间时分配节点。对于“区间加、区间最大值”，可以把完整覆盖的贡献永久留在当前节点。

- `cover` 统计在此处完整覆盖并停止递归的次数。一次预订可以拆分到若干互不重叠的节点。
- `mx` 统计当前子树的最大贡献，包含自己的 `cover`，不含祖先贡献。空孩子的局部贡献是 0。
- 不变量为 `mx = cover + max(left.mx, right.mx)`。沿根到某个时刻的路径累加 `cover`，恰好得到该时刻的重叠数。

取值域 `[0,10)`，依次加入 `[0,5)`、`[2,7)`、`[3,5)`，根返回 **1、2、3**。第二个会议分成 `[2,5)` 和 `[5,7)` 两块，第三个会议只新增一个节点。

```mermaid
flowchart TD
    R["[0,10) · cover 0 · mx 3"] --> A["[0,5) · cover 1 · mx 3"]
    R --> B["[5,10) · cover 0 · mx 1"]
    A --> C["[2,5) · cover 1 · mx 2"]
    B --> D["[5,7) · cover 1 · mx 1"]
    C --> E["[3,5) · cover 1 · mx 1"]
    classDef path fill:#dbeafe,stroke:#2563eb,color:#1e3a8a
    class R,A,C,E path
```

查询 `[3,5)` 时，最深节点的 `mx` 只有 1。返回途中还需加上 `[2,5)` 和 `[0,5)` 的两个 `cover`。这种**标记永久化**写法与上一节会清空父标记的常规 `push` 采用不同的不变量，不能重复计算。

```cpp
class Calendar {
    struct Node {
        int cover = 0, mx = 0;
        std::unique_ptr<Node> left, right;
    };
    using Ptr = std::unique_ptr<Node>;
    Ptr root_;
    int limit_;

    static int peak(const Ptr& p) { return p ? p->mx : 0; }

    static void add(Ptr& p, int l, int r, int a, int b) {
        if (b <= l || r <= a) return;
        if (!p) p = std::make_unique<Node>();
        if (a <= l && r <= b) {
            ++p->cover;
            ++p->mx;
            return;
        }
        int m = l + (r - l) / 2;
        add(p->left, l, m, a, b);
        add(p->right, m, r, a, b);
        p->mx = p->cover + std::max(peak(p->left), peak(p->right));
    }

    static int query(const Ptr& p, int l, int r, int a, int b) {
        if (!p || b <= l || r <= a) return 0;
        if (a <= l && r <= b) return p->mx;
        int m = l + (r - l) / 2;
        return p->cover + std::max(query(p->left, l, m, a, b),
                                    query(p->right, m, r, a, b));
    }

public:
    explicit Calendar(int limit = 1'000'000'000) : limit_(limit) {
        assert(limit > 0);
    }

    int maxOn(int a, int b) const {
        assert(0 <= a && a < b && b <= limit_);
        return query(root_, 0, limit_, a, b);
    }

    int book(int a, int b) { // 732
        assert(0 <= a && a < b && b <= limit_);
        add(root_, 0, limit_, a, b);
        return peak(root_);
    }

    bool tryBook(int a, int b, int capacity) { // 729: 1, 731: 2
        if (maxOn(a, b) >= capacity) return false;
        book(a, b);
        return true;
    }
};
```

`Ptr&` 使递归可直接写回父节点的孩子指针。先判断不相交，避免创建无关节点。只读查询不会分配节点。代码只接受非空的整数区间，且只做正增量，所以不相交可返回 0。一般有负值的区间最大值查询要单独处理不相交的单位元。

设值域宽度为 U，m 次预订的时间上界为 O(m log U)，空间上界为 O(1 + m log U)。若对分配成本敏感，可用节点池和整数索引，注意 `vector` 扩容时引用会失效。

### 4.2 另一条路，维护差分的最大前缀

每次把 `D[start]` 加 1，`D[end]` 减 1。对差分做前缀和就得到活跃数。**普通求和 BIT 能查某个时刻的活跃数，732 还需要所有时刻中的最高值。** 例如 `[1,-1,1,-1]` 与 `[1,1,-1,-1]` 的总和都是 0，最高前缀却是 1 和 2。

让节点维护区间总和 `sum` 和允许空前缀的最大前缀和 `best`。拼接两段时，最优前缀要么完全在左段，要么包含整个左段再接右段的某个前缀。

```cpp
struct Summary {
    i64 sum = 0, best = 0;
};

struct Combine {
    Summary operator()(Summary l, Summary r) const {
        return {l.sum + r.sum, std::max(l.best, l.sum + r.best)};
    }
};

class DeltaCalendar {
    std::vector<i64> delta_;
    SegTree<Summary, Combine> tree_;

    void change(size_t t, i64 d) {
        i64 value = (delta_[t] += d);
        tree_.set(t, {value, std::max<i64>(0, value)});
    }

public:
    explicit DeltaCalendar(size_t endpointCount)
        : delta_(endpointCount),
          tree_(std::vector<Summary>(endpointCount), Summary{}, Combine{}) {}

    i64 book(size_t a, size_t b) {
        assert(a < b && b < delta_.size());
        change(a, 1);
        change(b, -1);
        return tree_.all().best;
    }
};
```

这里传入的是端点排名，**结束端点也要有槽位**。同一时刻的开始与结束先合并为净变化，两端都更新完再读根。已知 K 个不同端点时，每次预订两次单点更新，时间 O(log K)，空间 O(K)，无需 Lazy。端点预先未知且值域很大时，可选上一种动态开点方案。

## 5 Merkle Tree

### 5.1 Key 决定位置吗

先区分**怎样找到叶子**和**叶子及其祖先存什么**。

| 结构 | 位置由什么决定 | 节点存什么 |
|---|---|---|
| 按序记录的 Merkle Tree | 记录序号和约定的树形 | 叶子存记录摘要，内部节点存左右摘要合成的摘要 |
| Sparse Merkle Tree 的常见设计 | 固定位宽的 key 或 key 摘要的各个比特 | 路径对应的子树摘要，空子树可用约定的默认摘要 |
| 求和线段树 | 数组下标与区间划分 | 区间内数值之和 |

例如日志按写入顺序记录交易 ID `1005,1002,1008,1001`。第三条的叶子下标是 2。ID 可以属于记录的编码内容，按 ID 随机查询则可以另建 `id → index` 的索引。若要按价格、ID 或时间排序，先把顺序定义为协议的一部分。

### 5.2 从一条记录重算根

沿用这八个整数，示例把每个值编码成**一个无符号字节**，值 2 对应 `0x02`。按 [RFC 9162 第 2.1.1 节](https://www.rfc-editor.org/rfc/rfc9162.html#section-2.1.1) 的分域方式，令 H 为 SHA-256，`||` 表示按顺序拼接原始字节。

- 叶子摘要 `L(x) = H(0x00 || x)`。
- 内部摘要 `M(left,right) = H(0x01 || left || right)`。
- 记 `H[l,r)` 为对应子树的摘要。左右次序和树的分组都要保持一致，不能像求和一样任意重新加括号。

现在验证 **index 2 的记录值是 1**。假设已知可信根、树大小 8 和目标下标 2。图中蓝色是验证者计算的节点，黄色是对方提供的兄弟摘要。

```mermaid
flowchart TD
    R["根 H[0,8)"] --> P["H[0,4)"]
    R --> S3["③ H[4,8)"]
    P --> S2["② H[0,2)"]
    P --> Q["H[2,4)"]
    Q --> X["L(1) · 下标 2"]
    Q --> S1["① H[3,4)"]
    classDef calculated fill:#dbeafe,stroke:#2563eb,color:#1e3a8a
    classDef proof fill:#fef3c7,stroke:#b45309,color:#78350f
    class R,P,Q,X calculated
    class S1,S2,S3 proof
```

| 当前值 | 收到的兄弟摘要 | 兄弟方向 | 计算结果 |
|---|---|---|---|
| L(1) | H[3,4) | 右 | M(当前, 兄弟) 得到 H[2,4) |
| H[2,4) | H[0,2) | 左 | M(兄弟, 当前) 得到 H[0,4) |
| H[0,4) | H[4,8) | 右 | M(当前, 兄弟) 得到候选根 |

比较候选根与可信根。这就是 **Inclusion Proof（包含证明）**。八个叶子只需 3 个兄弟摘要，共 96 字节，不含记录、下标、树大小和签名。约一百万个叶子的此类树最多需要 20 个兄弟摘要，即 640 字节。

**可信根从哪里来？** 例如验证过签名的树头（Signed Tree Head）或先前独立保存的检查点。若所有数据连同未经认证的根都来自同一个来源，比较只能说明它们彼此一致。包含证明也不判断业务记录最初录入是否正确。

### 5.3 五个叶子怎么分

按 RFC 9162，n > 1 时，令 k 为严格小于 n 的最大 2 的幂，左子树包含前 k 个叶子。5 分为 4+1，6 分为 4+2，8 分为 4+4。因此从 4 条追加到 5 条时，可以直接复用前 4 条的旧根作为左孩子。其他协议可能有不同的分组规则。

| 问题 | 需要的信息 |
|---|---|
| 两个副本的同一版本是否一致 | 对齐记录顺序、编码、快照版本和分组规则，再比较根 |
| 哪条记录不同 | 若叶子位置相同、只改一处，比较缓存的子摘要，沿不同分支下探 O(log n) 层。多处差异或插入导致位置平移时，可能访问大量节点 |
| 下标 i 的记录属于这个版本吗 | Inclusion Proof 加可信树头 |
| 新日志是否完整保留了旧日志的前缀 | Consistency Proof（一致性证明）加两个版本的可信树头 |

### 5.4 C++ 固定八叶示例

下面用 OpenSSL 提供的 SHA-256。为便于观察左右次序，示例**只验证八个叶子**，用下标的三个低位依次决定兄弟方向。任意大小的树还要根据实际树形校验路径，见 [RFC 9162 的包含证明验证步骤](https://www.rfc-editor.org/rfc/rfc9162.html#section-2.1.3.2)。

```cpp
#include <openssl/sha.h>

using Byte = unsigned char;
using Digest = std::array<Byte, SHA256_DIGEST_LENGTH>;

template<size_t N>
Digest digest(const std::array<Byte, N>& bytes) {
    Digest out{};
    if (!SHA256(bytes.data(), bytes.size(), out.data()))
        throw std::runtime_error("SHA256 failed");
    return out;
}

Digest leaf(Byte x) {
    return digest(std::array<Byte, 2>{0x00, x});
}

Digest join(const Digest& left, const Digest& right) {
    std::array<Byte, 1 + 2 * SHA256_DIGEST_LENGTH> input{};
    input[0] = 0x01;
    auto next = std::copy(left.begin(), left.end(), input.begin() + 1);
    std::copy(right.begin(), right.end(), next);
    return digest(input);
}

bool verify8(Byte value, size_t index, const std::array<Digest, 3>& proof,
             const Digest& trustedRoot) {
    if (index >= 8) return false;
    auto current = leaf(value);
    for (const auto& sibling : proof) {
        current = (index & 1) ? join(sibling, current) : join(current, sibling);
        index >>= 1;
    }
    return current == trustedRoot;
}
```

按上述字节编码，原数组的 SHA-256 树根用十六进制写为 `7749c0611f9cb97fc23b881e6910658c452db34965e0862b65d4d94e18aa53b0`。仅把下标 2 改成 100 后为 `13432e17c11338d38b683f537ce70b45fda4cb8bfc512aa9da62bdd7fd9a7c28`。若把整数转成十进制文本或改变序列化宽度，得到的根也会改变。

## 6 运行示例

```cpp
int main() {
    const std::vector<i64> a{2, 5, 1, 3, 4, 7, 6, 8};
    PrefixSum p(a);
    Fenwick bit(a);
    SegTree seg(a, i64{0}, std::plus<i64>{});
    assert(p.sum(2, 7) == 21 && p.sum(0, 0) == 0);
    assert(bit.sum(2, 7) == 21 && seg.query(2, 7) == 21);
    bit.set(2, 100);
    seg.set(2, 100);
    assert(bit.sum(2, 7) == 120 && seg.query(2, 7) == 120);
    assert(bit.prefix(8) == 135 && seg.all() == 135);
    assert(seg.query(8, 8) == 0);

    Fenwick qty(std::vector<i64>{10, 20, 15, 30, 25});
    assert(qty.firstAtLeast(45) == 2 && qty.firstAtLeast(50) == 3);
    assert(qty.firstAtLeast(101) == 5);
    SegTree words(std::vector<std::string>{"a","b","c","d","e"},
                  std::string{}, std::plus<std::string>{});
    assert(words.query(1, 5) == "bcde");

    Calendar direct(10), one(10), two(10);
    DeltaCalendar diff(11); // Endpoint indices 0..10.
    auto checkBooking = [&](int l, int r, int expected) {
        int x = direct.book(l, r);
        i64 y = diff.book(l, r);
        assert(x == expected && y == expected);
    };
    checkBooking(0, 5, 1);
    checkBooking(2, 7, 2);
    checkBooking(3, 5, 3);
    assert(direct.maxOn(3, 5) == 3 && direct.maxOn(5, 7) == 1);
    assert(one.tryBook(0, 5, 1) && one.tryBook(5, 7, 1));
    assert(!one.tryBook(4, 6, 1) && one.maxOn(0, 7) == 1);
    assert(two.tryBook(0, 5, 2) && two.tryBook(2, 7, 2));
    assert(!two.tryBook(3, 5, 2) && two.maxOn(0, 10) == 2);

    // Heap indices 8..15 hold the leaves. This local tree is a test fixture.
    std::array<Digest, 16> h{};
    for (size_t i = 0; i < 8; ++i) h[8+i] = leaf(static_cast<Byte>(a[i]));
    for (size_t i = 7; i > 0; --i) h[i] = join(h[2*i], h[2*i+1]);
    const std::array<Digest, 3> proof{h[11], h[4], h[3]};
    assert(verify8(1, 2, proof, h[1]));
    assert(!verify8(100, 2, proof, h[1]));
    assert(!verify8(1, 3, proof, h[1]));
    auto reordered = proof;
    std::swap(reordered[0], reordered[1]);
    assert(!verify8(1, 2, reordered, h[1]));
    std::cout << "All checks passed\n";
}
```

在本文件所在目录执行。需要支持 C++20 的编译器、OpenSSL 开发头文件和 `libcrypto`，保留断言，勿加 `-DNDEBUG`。示例把本地计算的根当成测试基准，实际验证时应从可信来源获取树头。

```bash
work=$(mktemp -d)
awk '/^```cpp$/ {keep=1; next} /^```$/ {keep=0} keep' \
    Prefix_Sum_Fenwick_Segment_Merkle_CN.md > "$work/range_trees.cpp"
g++ -std=c++20 -O2 -Wall -Wextra -pedantic "$work/range_trees.cpp" -lcrypto -o "$work/range_trees"
"$work/range_trees"
```

预期输出为 `All checks passed`。

## 7 面试速查

| 追问 | 回答要点 |
|---|---|
| 前缀和与线段树本质差别是什么 | 前缀和缓存同起点的累积量，用消去法恢复区间。线段树缓存分层区间，用结合律拼接，单点只影响一条祖先路径。 |
| 为什么 Fenwick 加减同一个 lowbit | 减去块长就越过已统计的块，加上块长就到包含它的下一块。 |
| BIT 能不能支持区间更新 | 差分加一棵 BIT 可做区间加、单点查。再加一棵维护加权差分，可以支持区间加、区间求和。 |
| 何时选线段树 | 需要任意点赋值后的最大值、按顺序合并多个字段，或有可高效组合的区间操作时。 |
| 可以用普通求和 BIT 直接求会议峰值吗 | 它能查指定时刻的前缀。要从根直接得到所有前缀的最大值，还要维护最大前缀信息。 |
| 线段树和 Merkle Tree 都有父子聚合，差在哪 | 区间聚合支持按结合律重新分组。Merkle 摘要依赖指定树形和左右顺序，证明提供的是重算根所需的兄弟摘要。 |
| 能否只比较两个根就定位不同记录 | 根只能先判断是否一致。定位还需要双方按同一规则分区的子树摘要。 |

**建议练习顺序**　[303 静态区间和](https://leetcode.com/problems/range-sum-query-immutable/) → [307 动态区间和](https://leetcode.com/problems/range-sum-query-mutable/) → [315 右侧更小元素计数](https://leetcode.com/problems/count-of-smaller-numbers-after-self/) → [731 限制重叠](https://leetcode.com/problems/my-calendar-ii/) → [732 最大重叠](https://leetcode.com/problems/my-calendar-iii/)。最后手写八个叶子的包含证明，交换两个兄弟摘要的位置，检查验证结果。

### 延伸阅读

- [仓库内的《区间数据结构》](./区间数据结构.md) 覆盖区间问题分类、扫描线、坐标压缩和更多模板。本文的外部区间均为左闭右开，迁移闭区间代码时先转换右端点。
- [USACO Guide · Prefix Sums](https://usaco.guide/silver/prefix-sums)
- [CP-Algorithms · Fenwick Tree](https://cp-algorithms.com/data_structures/fenwick.html) 与 [Segment Tree](https://cp-algorithms.com/data_structures/segment_tree.html)
- [RFC 9162 · Merkle Trees](https://www.rfc-editor.org/rfc/rfc9162.html#section-2.1)、[一致性证明](https://www.rfc-editor.org/rfc/rfc9162.html#section-2.1.4) 与 [签名树头](https://www.rfc-editor.org/rfc/rfc9162.html#section-4.10)
- [OpenSSL · SHA256](https://docs.openssl.org/3.5/man3/SHA256_Init/)
