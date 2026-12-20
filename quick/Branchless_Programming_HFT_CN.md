# Branchless Programming | C++ 低延迟交易面试速记

**面试主线**：为什么预测失败代价高 → CMOV → Bid/Ask 数据选择 → 代价与实测。

## 1. 中英文面试回答

### 中文

分支预测失败时，CPU 需要丢弃错误路径上的推测执行结果，重新从正确路径取指。对于难以预测的条件，可以尝试用数据依赖替代控制依赖。比如 `flag ? a : b`，如果两个整数已经在寄存器里，x86 编译器可能用 `CMOV` 完成选择。

在我们的 FX 交易系统里，很多操作都取决于当前是 Bid 还是 Ask。如果两边的处理逻辑相同，我可以把两侧的订单簿放进数组，用 Side 直接索引。在处理入口拿到对应的引用，后续更新价格、数量和统计信息时都复用它。如果两边的比较方向也不同，我可以在入口分派一次，用模板和 `if constexpr` 在编译期确定比较方向。

如果 Side 在整个批次中保持不变，原来的分支可能已经很好预测。提前选择数据的收益可能主要来自减少重复指令。另一方面，`CMOV` 可能延长关键路径，查表也可能增加内存访问。我会检查优化后的汇编，用真实行情顺序回放，比较每条消息的预测失败次数、CPU 周期和 p99.9 延迟。

### English

A branch misprediction can be expensive because the CPU has to discard speculative work on the wrong path and redirect instruction fetching. For an unpredictable condition, we can sometimes replace a control dependency with a data dependency. For example, on x86, the compiler may turn `flag ? a : b` into a conditional move when both values are already in registers.

In our FX trading system, a lot of the logic depends on whether we're processing the bid or the ask. If both sides follow the same logic, I can use the side as an array index, select the right book upfront, and reuse that reference throughout the hot path. If the comparison direction also differs, I can dispatch once at the entry point and use a template parameter and `if constexpr` to resolve the direction at compile time.

If the side stays the same throughout a batch, the original branch may already be predictable. The benefit may come from executing fewer instructions. A conditional move can also extend the critical path, and a table lookup can add a memory access. I'd inspect the optimized assembly and replay representative market data to compare branch misses per message, cycles per message, and p99.9 latency.

## 2. 先区分三种优化

| 做法 | 还剩哪些分支 | 适用条件 |
|---|---|---|
| Branchless selection | 目标选择可用 `CMOV`、`SETcc` 或索引寻址完成 | 两个候选值容易得到，或数据可以直接索引 |
| Branch hoisting | 可能保留入口判断，循环内复用结果 | 条件在该范围内保持不变 |
| Compile-time specialization | 入口可能有运行时分派，实例内部无 Side 判断 | 行为随 Side 改变，如价格比较方向 |

**判断标准看机器码。** `if/else` 和 `?:` 可能生成相同指令。局部 branchless 也允许存在循环回跳、边界检查和其他业务分支。

预测正确时，CPU 可以沿预测路径提前执行后续工作。`CMOV` 把条件和候选值引入结果的依赖链，后续依赖结果的指令可能需要等待。若某一路需要昂贵计算或额外加载，保留分支可能更划算。C++ 的 `?:` 只求值被选中的表达式，手工改写时要保留异常、副作用和访问安全性。

## 3. HFT 主例：Bid/Ask 数据和逻辑如何分开

### 3.1 重复判断 → 入口选择一次

以下为业务伪代码，假设一个批次内所有更新属于同一侧。

```cpp
for (const auto& u : updates) {
    if (side == Side::Bid) updateLevel(bids, u);
    else                   updateLevel(asks, u);

    if (side == Side::Bid) updateVolume(bids, u);
    else                   updateVolume(asks, u);
}
```

```cpp
auto& book = (side == Side::Bid) ? bids : asks;
for (const auto& u : updates) {
    updateLevel(book, u);
    updateVolume(book, u);
}
```

两侧类型相同时，用 `auto&` 保留引用，避免复制。编译器也可能自动外提判断或拆分循环。若同一批次混合 Bid/Ask，必须按更新选择，不能沿用第一条消息的 Side。

### 3.2 Lookup Table / Array Indexing

```cpp
enum class Side : std::uint8_t { Bid = 0, Ask = 1 };
std::array<Book, 2> books{};

auto& book = books[static_cast<std::size_t>(side)];
update(book, price, qty);
```

把 Side 映射为地址偏移。内联存储的 `Book` 可以直接计算地址，指针表可能多一次间接加载。外部协议字段要先验证、映射成 0 或 1，不能直接把字符编码当下标。

简化版 `int sidePrice(const int* prices, bool ask)` 返回 `prices[ask]`。GCC 14.2、x86-64、`-O3` 实测如下，比例因子 4 来自 `sizeof(int)`。

```asm
movzx   esi, sil
mov     eax, DWORD PTR [rdi+rsi*4]
ret
```

另一个例子是成交后更新净仓位。假设从本方视角 Bid 成交为买入，Ask 成交为卖出，数量和仓位均为有符号整数，运算不溢出。

```cpp
constexpr std::array<int, 2> direction{+1, -1};
position += direction[static_cast<std::size_t>(side)] * qty;
```

### 3.3 比较方向不同 → 模板实例化

```cpp
template<Side S>
void process(Book& book, Price price) {
    if constexpr (S == Side::Bid) {
        if (price > book.bestPrice) book.bestPrice = price;
    } else {
        if (price < book.bestPrice) book.bestPrice = price;
    }
}

if (side == Side::Bid) process<Side::Bid>(bids, price);
else                   process<Side::Ask>(asks, price);
```

仅演示已有最优价时新增报价的比较，删除最优档需要另行处理。每个实例中的 Side 判断在编译期消除，价格比较仍在运行时执行。代价是可能增大代码体积和 I-cache 压力。这里使用同一个函数模板的两个实例，无需写显式特化。

## 4. 七个经典例子

| 例子 | 常见实现 | 主要代价或限制 |
|---|---|---|
| 1. Min / Max | CMOV | 条件与候选值的依赖链 |
| 2. Conditional Counting | SETcc + ADD | 累加依赖，可尝试向量化 |
| 3. Conditional Sum | 选择 x 或 0 | 可能执行额外计算 |
| 4. Bit Mask Selection | AND / OR / XOR | 额外指令和可读性 |
| 5. Lookup Table | 索引寻址，见 §3.2 | 索引范围与缓存局部性 |
| 6. Filtering | 无条件写入，按条件推进 | 额外写流量 |
| 7. SIMD FIX Parsing | 比较、提取掩码、遍历置位 | 边界与匹配密度 |

下列标为实测的汇编来自 GCC 14.2、x86-64、`-O3`，仅代表这些简化函数。代码片段按 C++20 编写。

### 1. Min / Max

```cpp
int better(int a, int b) { return a > b ? a : b; }
```

实测生成：

```asm
cmp     edi, esi
mov     eax, esi
cmovge  eax, edi
ret
```

相等时任选一方结果相同。类似场景包括 Best Bid、Best Ask、风险限额和 `std::clamp(price, lower, upper)`，后者要求上下界有序。

### 2. Conditional Counting

```cpp
// 两种等价写法，任选其一
if (price > threshold) ++count;
count += (price > threshold);
```

比较结果转为 0 或 1。对 `unsigned inc(unsigned count, int price, int threshold)` 的第二种写法，实测生成：

```asm
xor     eax, eax
cmp     esi, edx
setg    al
add     eax, edi
ret
```

完整循环可能生成不同代码。同一环境下，连续整数数组计数的向量化主体使用 `pcmpgtd` 和 `psubd`，每次处理 4 个整数。比较为真时对应通道为全 1，减去该值相当于加 1。

### 3. Conditional Sum 与排序数组问题

```cpp
// A
for (int x : data)
    if (x >= 128) sum += x;

// B，使用独立且清零的累加器
for (int x : data)
    sum2 += (x >= 128) ? x : 0;
```

也可写成 `sum2 += x * (x >= 128)`，这里假设整数运算不溢出。浮点数需考虑 NaN、无穷大等语义。

**Why can a sorted array be faster than a random array?** 若生成了数据相关跳转，排序后条件通常只切换一次。独立且接近 50/50 的随机结果难预测，99% 为真的序列则容易预测。50/50 的交替序列也可能很容易预测，因此要看时间顺序。若已向量化或生成条件移动，这种差距可能消失。比较时排除排序开销。

### 4. Bit Mask Selection

```cpp
std::uint32_t select(bool flag, std::uint32_t a, std::uint32_t b) {
    std::uint32_t mask = 0u - static_cast<std::uint32_t>(flag);
    return (a & mask) | (b & ~mask);
    // 等价表达式：b ^ ((a ^ b) & mask)
}
```

`true` 得到 `0xFFFFFFFF`，选择 a。`false` 得到 0，选择 b。利用无符号模运算。标量代码优先考虑清晰的 `?:`，掩码思路也适用于 SIMD。

### 5. Lookup Table / Array Indexing

见 §3.2。面试时可以说 “I use the side as an array index to select the book upfront and reuse the reference throughout the hot path.”

### 6. Branchless Filtering

```cpp
// A
std::size_t j = 0;
for (auto x : input)
    if (x > threshold) output[j++] = x;

// B
j = 0;
for (auto x : input) {
    output[j] = x;
    j += (x > threshold);
}
```

输入 `{3, 8, 2, 9, 7}`，阈值 5。B 的执行过程如下。

| x | 写入下标 | 更新后的 j | 有效前缀 |
|---:|---:|---:|---|
| 3 | 0 | 0 | 空 |
| 8 | 0 | 1 | 8 |
| 2 | 1 | 1 | 8 |
| 9 | 1 | 2 | 8, 9 |
| 7 | 2 | 3 | 8, 9 |

只读取 `[0, j)`。B 会覆盖有效前缀以外的位置。使用独立输出缓冲区时，预先 `resize(input.size())` 可保证可写，只有 `reserve` 不够。B 保留了 j 的跨迭代依赖，可能加重 Store Buffer 压力。淘汰率高或赋值有副作用时尤其要小心。

### 7. SIMD FIX Parsing

```cpp
// Scalar
for (std::size_t i = 0; i < 32; ++i)
    if (data[i] == '\x01') process(i);
```

```cpp
// AVX2，要求 data 起始的 32 字节均可读
const auto v = _mm256_loadu_si256(
    reinterpret_cast<const __m256i*>(data));
const auto delim = _mm256_set1_epi8('\x01');
const auto eq = _mm256_cmpeq_epi8(v, delim);
auto mask = static_cast<std::uint32_t>(_mm256_movemask_epi8(eq));
while (mask) {
    const auto index = std::countr_zero(mask);
    process(index);
    mask &= mask - 1;
}
```

| 指令 | 作用 |
|---|---|
| VPCMPEQB | 同时比较 32 个字节 |
| VPMOVMSKB | 将每个字节的最高位收集成 32 位掩码 |
| TZCNT | 计算尾部零位数，定位最低置位 |
| BLSR | 清除最低置位 |

后两条依赖 BMI1 支持和编译器选择。AVX2 版本需在支持该指令集的 CPU 上执行。`loadu` 允许未对齐访问，尾部不足 32 字节时仍需安全处理，例如改用标量扫描。假设 `process` 不修改尚未处理的输入。该写法消除逐字节条件跳转，保留按匹配数迭代的循环，结合了数据级并行（DLP）和位操作。

## 5. 怎么证明更快

1. 检查两版输出一致，特别测试空输入、全命中、全不命中、混合 Side、FIX 尾块。确保 benchmark 消费结果，防止编译器删除计算。
2. 用生产编译参数检查最终热路径。若两个版本生成相同机器码，就不能把差异归因于源码中的 `if` 和 `?:`。
3. 分别测同侧连续、交替、独立随机、偏斜分布，最后用保留消息先后顺序的真实行情回放。固定 CPU、预热、重复测量，排除数据生成和日志开销。

```bash
g++ -std=c++20 -O3 -march=native -S -masm=intel benchmark.cpp -o benchmark.s
g++ -std=c++20 -O3 -march=native benchmark.cpp -o benchmark
perf stat -r 5 -e cycles,instructions,branches,branch-misses ./benchmark
```

| 指标 | 如何解释 |
|---|---|
| branches / message | 每条消息执行多少分支 |
| branch-misses / message | 每条消息预测失败多少次 |
| branch-misses / branches | 预测失败占比，分母也会变化 |
| instructions / message | 额外计算是否抵消了分支节省 |
| cycles / message | 固定工作量下的平均 CPU 成本 |
| p99.9 latency | 用逐消息计时或延迟直方图单独测量，`perf stat` 不直接提供 |

**常见追问：预测失败率升高，性能还能改善吗？** 可以。假设相同消息量下，分支从 1000 次减到 200 次，预测失败从 10 次减到 6 次。失败率从 1% 升到 3%，实际失败次数下降 40%。最终仍要看周期和尾延迟。这是算例，未实测业务收益。

## 6. 英文术语与追问速记

| 中文 | English |
|---|---|
| 分支预测失败 | branch misprediction，性能计数器常写 branch-misses |
| 条件移动 | conditional move |
| 控制依赖转为数据依赖 | convert a control dependency into a data dependency |
| 查表 / 数组索引 | table lookup / array indexing |
| 分支外提 | branch hoisting |
| 提前选择数据结构 | select the relevant data structures upfront |
| 消除重复条件检查 | eliminate redundant conditional checks |
| 编译期消除分支 | compile-time branch elimination |
| 延长关键路径 | extend the critical path |
| 尾延迟 | tail latency |

**Can a predictable branch beat CMOV?** Yes. With a correct prediction, the CPU can start executing the predicted path before the condition is resolved. A conditional move can put that condition on the critical path.

**How would you optimize a FIX delimiter scan?** I'd compare 32 bytes at a time with AVX2, extract a bit mask, and iterate over the set bits. This removes the per-byte conditional branch while retaining a loop over matches.

**参考**：[LLVM X86CmovConversion](https://llvm.org/doxygen/X86CmovConversion_8cpp_source.html) 展示了编译器在成本模型认为有利时把 CMOV 转回分支的实现。[GCC Conditional Expressions](https://gcc.gnu.org/onlinedocs/gccint/Conditional-Expressions.html) 说明条件表达式与控制流在中间表示中的转换。
