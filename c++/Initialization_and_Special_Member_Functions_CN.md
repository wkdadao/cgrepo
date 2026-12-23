# C++ 初始化、特殊成员函数与 vector 元素搬迁

以 C++20 为主，标出 C++17 的差异。除特别说明，变量均为函数内的非静态局部变量，示例彼此独立，假设操作成功。

## 1. 从一道 vector 面试题开始

```cpp
struct A {};

std::vector<A> make_vector() {
    std::vector<A> v;
    for (int i = 0; i < 10; ++i)
        v.push_back({});
    return v;
}
```

**先问清楚要数什么。** 这里有 10 个临时对象、10 个插入位置，还可能有扩容搬迁。对象数量、构造函数的语义调用次数、汇编里的 `call` 条数是三个不同的量。

- 对这个空聚合类，`push_back({})` 选中 `push_back(A&&)`。空列表聚合初始化临时对象，不调用 `A()`。可以按 `push_back(A{})` 理解本例，但 `{}` 本身没有类型。
- 用临时对象初始化新元素，通常走移动构造。分号处临时对象生命周期结束。绑定到引用参数的临时对象与容器中的元素是两个对象。
- 扩容时需要把已有元素放进新存储区。标准没有指定容量增长倍数。具体实现对这个简单类型可以批量搬迁。
- `return v;` 允许 NRVO。若未发生 NRVO，通常调用 vector 的普通移动构造，接管原有存储，新增的元素级移动次数仍为 0。这里没有传入其他 allocator。

### 计数示例

GCC 14.2 搭配本次测试环境的 libstdc++，C++17 和 C++20 都观测到以下容量变化。

| 插入第几个元素 | 新容量 | 需要搬迁的旧元素数 |
|---:|---:|---:|
| 1 | 1 | 0 |
| 2 | 2 | 1 |
| 3 | 4 | 2 |
| 5 | 8 | 4 |
| 9 | 16 | 8 |

设每次扩容前的 size 之和为 R。本例 R = 1 + 2 + 4 + 8 = 15。**下面按逐元素移动并销毁旧对象的模型推算**，实测的是容量，没有测量函数调用。

| 来源 | 聚合初始化 | 默认构造 | 移动构造 | 析构 |
|---|---:|---:|---:|---:|
| 临时对象 | 10 | 0 | 0 | 10 |
| 新元素插入 | 0 | 0 | 10 | 0 |
| 扩容搬迁 | 0 | 0 | 15 | 15 |
| 返回 vector | 0 | 0 | 0 | 0 |
| 返回结果最终销毁 | 0 | 0 | 0 | 10 |
| 累计 | 10 | 0 | 25 | 35 |

这个模型中拷贝构造和两种赋值均为 0。返回时还有 10 个元素存活，所以此时累计析构 25 次。**25 和 35 都不能当作标准保证的实际调用数。** 对原题的空类，生成代码中可能找不到任何 `A` 的特殊成员函数调用。

### 两个追问

| 循环前先执行 `v.reserve(10)` | 每次插入的语义，限原题 `A` |
|---|---|
| `v.push_back({});` | 聚合初始化临时对象，再从临时对象移动构造元素 |
| `v.emplace_back();` | 默认 allocator 在目标位置以 `A()` 的方式值初始化，选择默认构造函数，无中间临时对象 |

`reserve` 只预留容量，size 仍为 0。若直接需要 10 个元素，可写 `std::vector<A> v(10);`。单独改用 emplace 并不能消除扩容。

## 2. 编译器到底有没有生成函数？

对 `struct A {};`，以下六个特殊成员函数都会被隐式声明，且都是 trivial。签名只用于说明，手写进类会改变它的性质。

| 特殊成员函数 | 签名 |
|---|---|
| 默认构造 | `A()` |
| 拷贝构造 | `A(const A&)` |
| 移动构造 | `A(A&&)` |
| 拷贝赋值 | `A& operator=(const A&)` |
| 移动赋值 | `A& operator=(A&&)` |
| 析构 | `~A()` |

1. **Implicit declaration** 决定有哪些函数可以参与重载决议。有声明的函数也可能被定义为 deleted。
2. **Implicit definition** 在规则要求时提供定义，例如发生 ODR-use 或常量求值需要定义时。对原题，单看 `A{}` 并不需要调用默认构造函数。
3. **Code generation** 决定是否有独立函数符号、调用指令或内联后的实际工作。即使在 `-O0` 下，trivial 默认构造也可能没有调用指令。即使构造函数 non-trivial，优化器也可能消除无可观察效果的空函数调用。

**插桩陷阱**：手写打印日志的构造函数会改变 triviality 和聚合资格。手写析构函数（包括显式声明 `~A() = default;`）会抑制移动构造和移动赋值的隐式声明。仅手写默认构造函数没有这个效果。用日志测到的是修改后类型的行为。

## 3. 四种默认构造函数写法

```cpp
struct A { int x; };
struct B { int x; B() = default; };
struct C { int x; C() {} };
struct D { int x; D(); };
D::D() = default;
```

| 属性，限以上定义 | A | B | C | D |
|---|---|---|---|---|
| User-declared 默认构造 | 否 | 是 | 是 | 是 |
| User-provided 默认构造 | 否 | 否 | 是 | 是 |
| Trivial 默认构造 | 是 | 是 | 否 | 否 |
| 默认构造为 noexcept | 是 | 是 | 否 | 否 |
| Trivially copyable | 是 | 是 | 是 | 是 |
| C++17 aggregate | 是 | 是 | 否 | 否 |
| C++20 aggregate | 是 | 否 | 否 | 否 |

判断 `= default` 要看**首次声明**。首次声明就 default 的函数属于 user-declared，但不属于 user-provided。D 在首次声明之后才 default，属于 user-provided。C 的空函数体也属于 user-provided。B 能保持平凡默认构造还依赖成员和基类满足相应条件。

### 同一个 x 为什么有时是 0？

| 写法 | C++20 初始化过程 | 调用外层默认构造 | x |
|---|---|---|---|
| `A a;` | 默认初始化 | 是 | 未初始化 |
| `A a{};` | 聚合初始化，缺省的 x 从空列表初始化 | 否 | 0 |
| `B b;` | 默认初始化 | 是 | 未初始化 |
| `B b{};` | 值初始化，先零初始化，再默认初始化 | 是 | 0 |
| `C c;` 或 `D d;` | 默认初始化 | 是 | 未初始化 |
| `C c{};` 或 `D d{};` | 值初始化，跳过预先零初始化，再默认初始化 | 是 | 未初始化 |

C++17 下 `B b{};` 走聚合初始化，结果仍为 0。相同的值可以来自不同规则。将原题改成空类加类内 `A() = default;`，10 个临时对象在 C++17 和 C++20 对应 0 次和 10 次默认构造。改成 `A() {}` 后两者均为 10 次。

### 成员在构造函数体执行前如何初始化？

```cpp
struct Order {
    int qty;
    double price{};
    int* owner = nullptr;
    std::string symbol;
    Order() : qty(100) {}
};
```

成员按声明顺序初始化。对普通非委托构造函数，先看成员初始化列表，再看类内默认成员初始化器，均没有时通常默认初始化。这里 qty 为 100，price 为 0，owner 为空指针，symbol 为空字符串。去掉 `qty(100)` 后，局部 `Order o{};` 的 qty 就没有确定值。C++17/20 下读取这种未初始化的 int 会产生未定义行为。不要用打印它的方式验证。

## 4. 初始化规则速查

这些术语可以同时描述一行代码。例如 `B b{};` 是直接列表初始化，在 C++20 中对这里的 B 进行值初始化，值初始化又包含零初始化和默认初始化。

| 英文 | 示例 | 判断要点 |
|---|---|---|
| Default initialization 默认初始化 | `T t;` | 类选择默认构造，数组逐元素处理，普通标量不执行初始化 |
| Value initialization 值初始化 | `int()`、`new T()` | 标量得到零值。对这里的类，若选中非 user-provided 默认构造，先零初始化，再默认初始化 |
| Zero initialization 零初始化 | `static int n;` | 是初始化阶段，没有专用语法。指针得到空指针值，不保证等价于把内存逐字节写成 0 |
| Direct initialization 直接初始化 | `T t(arg);` | 构造函数候选可包含 explicit |
| Copy initialization 拷贝初始化 | `T t = expr;` | 按隐式转换规则初始化目标，详见下节 |
| List initialization 列表初始化 | `T t{1};`、`T t = {1};` | 分直接列表和拷贝列表，拒绝窄化转换 |
| Aggregate initialization 聚合初始化 | `A a{42};` | 直接初始化聚合元素。外层不调用构造函数，类类型成员可调用自己的构造函数 |
| Reference initialization 引用初始化 | `const A& r = A{};` | 关注绑定对象与临时对象生命周期，本例延长到局部引用生命周期结束 |
| Constant initialization 常量初始化 | `static constexpr int n = 42;` | 涉及静态或线程存储期变量的初始化时机 |

对静态或线程存储期变量，常量初始化和零初始化合称静态初始化。未进行常量初始化时先零初始化，若还有动态初始化则随后进行。不能把局部自动变量的未初始化结论直接套用到静态变量。

### 三个容易误判的语法

```cpp
std::vector<int> a(10, 20);  // 10 个 20
std::vector<int> b{10, 20};  // 2 个元素，10 和 20
A obj();                     // 函数声明，返回 A
A p(42);                     // 本文第 3 节的聚合 A，C++20 支持圆括号聚合初始化
A q{.x = 42};                // C++20 指定成员初始化
```

非空列表进入类构造函数重载决议时，优先考虑 initializer_list 构造函数。空列表遇到聚合类时先看聚合初始化，遇到有默认构造的非聚合类时通常走值初始化。聚合中缺省的普通成员优先使用类内初始值，否则从空列表初始化。缺省引用成员没有可用默认成员初始化器时会编译失败。

## 5. Copy initialization 与 copy constructor

**初始化形式决定适用规则，重载决议在需要时选择具体函数。** 先看目标对象是否已经存在，再看源表达式的类型和值类别。

```cpp
struct T {
    T() = default;
    T(int) {}
    T(const T&) = default;
    T(T&&) = default;
    T& operator=(const T&) = default;
};

T a;
T b = a;             // Copy initialization，拷贝构造
T c = std::move(a);  // Copy initialization，移动构造
T d = 42;            // Copy initialization，转换构造 T(int)
T e = T(42);         // Copy initialization，C++17 起直接构造 e
T f(a);              // Direct initialization，拷贝构造
b = a;               // 已有对象，调用拷贝赋值
```

最直接的反例是 `T c = std::move(a);` 和 `T f(a);`。前者有等号却移动构造，后者没有等号却拷贝构造。`std::move` 只做值类别转换。若没有声明移动构造，右值仍可能匹配 `const T&`。若显式删除的移动构造是最佳匹配，调用会编译失败。

### explicit 的影响

```cpp
struct X { explicit X(int) {} };
X a(42);       // OK
X b{42};       // OK
// X c = 42;   // 普通拷贝初始化不考虑这个 explicit 转换构造
// X d = {42}; // 拷贝列表初始化可以选中它，但选中 explicit 后程序不合法
X e = X(42);   // OK，显式构造同类型 prvalue
```

### 按值传参与返回

```cpp
void process(T);
T make1() { return 42; }
T make2() { return T(42); }
T make3() { T t; return t; }

void demo() {
    T t;
    process(t);             // 拷贝
    process(std::move(t));  // 移动
    process(42);            // 隐式转换
    process(T(42));         // C++17 起直接构造参数对象
}
```

按值参数和按值返回也使用拷贝初始化规则。`make2` 的同类型 prvalue 在 C++17 起直接构造结果对象，即使拷贝和移动都删除也可以成立，析构函数仍须可访问且未删除。`make3` 的具名局部对象适用可选 NRVO，未消除时本例会移动。写成 `return std::move(t);` 会失去 NRVO 资格。

## 6. 可复现实验

将下段保存为 `check.cpp`。只检查类型特征、合法常量表达式和容量变化，无须修改原题空类。

```cpp
#include <type_traits>
#include <vector>
#include <cstdio>

struct A { int x; };
struct B { int x; B() = default; };
struct C { int x; C() {} };
struct D { int x; D(); };
D::D() = default;

struct Item {
    Item(int) {}
    Item(const Item&) = delete;
    Item(Item&&) = delete;
};

int main() {
    static_assert(std::is_aggregate_v<A>);
    static_assert(std::is_aggregate_v<B> == (__cplusplus < 202002L));
    static_assert(std::is_trivially_default_constructible_v<B>);
    static_assert(!std::is_trivially_default_constructible_v<C>);
    static_assert(!std::is_trivially_default_constructible_v<D>);
    static_assert(std::is_trivially_copyable_v<C>);
    static_assert(A{}.x == 0 && B{}.x == 0);
    Item i = 42;
    Item j = Item(42);

    struct Empty {};
    std::vector<Empty> v;
    for (int n = 0; n < 10; ++n) {
        auto cap = v.capacity();
        v.push_back({});
        if (cap != v.capacity()) std::printf("%zu ", v.capacity());
    }
    std::puts("");
}
```

```bash
g++ -std=c++17 -pedantic-errors -fno-elide-constructors check.cpp -o check17 && ./check17
g++ -std=c++20 -pedantic-errors -fno-elide-constructors check.cpp -o check20 && ./check20
```

两种模式均通过，容量输出均为 `1 2 4 8 16`。删除拷贝和移动的 Item 仍能构造，说明编译器关闭可选消除后，C++17 的同类型 prvalue 规则仍然有效。若要检查机器码，可用 `-O0 -S` 和 `-O2 -S` 分别生成汇编。没有独立的 call 指令无法证明语言层面没发生构造。

## 7. 面试口述

**中文**　我会先确定初始化形式，再看源表达式的类型和值类别。拷贝初始化可能选择移动构造或转换构造，直接初始化也可以选择拷贝构造。原题的空类是聚合，花括号初始化临时对象时没有调用默认构造。扩容次数取决于实现，返回 vector 不需要逐个移动元素。

**English**　Copy initialization describes how the destination is initialized. The selected constructor depends on the source type and value category. In this example, the empty braces aggregate-initialize a temporary. Inserting it selects the rvalue overload. Reallocation may relocate existing elements, while returning the vector can transfer ownership of its storage without moving individual elements.

## 标准草案索引

- [C++17 聚合定义](https://timsong-cpp.github.io/cppwp/n4659/dcl.init.aggr) · [C++20 聚合定义](https://timsong-cpp.github.io/cppwp/n4861/dcl.init.aggr)
- [初始化规则](https://timsong-cpp.github.io/cppwp/n4861/dcl.init) · [列表初始化](https://timsong-cpp.github.io/cppwp/n4861/dcl.init.list) · [显式 default](https://timsong-cpp.github.io/cppwp/n4861/dcl.fct.def.default)
- [成员初始化](https://timsong-cpp.github.io/cppwp/n4861/class.base.init) · [拷贝消除](https://timsong-cpp.github.io/cppwp/n4861/class.copy.elision) · [vector 插入与扩容](https://timsong-cpp.github.io/cppwp/n4861/vector.modifiers)
