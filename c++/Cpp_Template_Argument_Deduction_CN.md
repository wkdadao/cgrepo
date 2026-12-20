# C++ 模板实参推导｜从函数调用到 tuple 解包

> **面试题**　为什么 `check_tuple_impl<Tuple, T>(seq)` 只写了两个模板实参，编译器却知道第三个参数包 `I...`？如果改成 class 或 variable template，谁来提供推导信息？
>
> **阅读方式**　以 C++20 为准。文中的 C++ 代码块按顺序拼接即可编译。注释中的错误调用供单独尝试。

## 1. 先找到推导信息来自哪里

在 `template<class T> void f(T)` 中，`T` 是模板形参（parameter）。调用 `f(42)` 时，编译器推导出的 `int` 是模板实参（argument）。平时说的“模板参数自动推导”通常指 **template argument deduction**。

可以先写下模式 P 和实际输入 A，再问哪些位置允许推导。下面三种写法都能从 `std::tuple<int, double>` 提取 `Ts... = int, double`。

| 场景 | 模式 P | 输入 A 的来源 |
|---|---|---|
| 函数调用 | `f(const std::tuple<Ts...>&)` | 调用处实参的类型，按引用等规则调整 |
| 类模板偏特化 | `Trait<std::tuple<Ts...>>` | 使用 `Trait<MyTuple>` 时给出的模板实参 |
| 变量模板偏特化 | `trait_v<std::tuple<Ts...>>` | 使用 `trait_v<MyTuple>` 时给出的模板实参 |

后两行里，调用方已经给出了 `MyTuple`。编译器要推导的是**偏特化自己声明的** `Ts...`。这与省略类模板实参的 CTAD 是两件事。

| 模板种类 | 全特化 | 偏特化 | 常用选择机制 |
|---|---|---|---|
| 函数模板 | 支持 | 不支持 | 重载决议、函数模板偏序、约束 |
| 类模板（含 struct） | 支持 | 支持 | 匹配偏特化，也可用 CTAD 推导类模板实参 |
| 变量模板 | 支持 | 支持 | 匹配偏特化 |
| 别名模板（using） | 不支持 | 不支持 | 委托给类模板，再取其成员类型 |

版本提示：变量模板始于 C++14，CTAD、折叠表达式和 inline 变量始于 C++17，`consteval` 与 `std::type_identity` 始于 C++20。

## 2. 同一个问题，三种解包方式

目标是判断 tuple 中是否存在与 T **完全相同**的元素类型。统一约定忽略外层容器的 cv/ref，保留元素自身的 cv/ref。

```cpp
#include <array>
#include <cstddef>
#include <tuple>
#include <type_traits>
#include <utility>

using Types = std::tuple<int, double, const long, float&>;
```

### 为什么主模板和偏特化的形参可以不同？

**主模板（Primary Template）与偏特化（Partial Specialization）各自声明独立的模板形参列表。名称、数量、声明顺序，甚至形参种类都可以不同。** 主模板可以提供默认实现，也可以只声明，留给特化提供定义。

```cpp
template<class Container>                  // 主模板只有一个类型形参
struct ArrayInfo {
    static constexpr bool matched = false;
};

template<std::size_t N, class U>           // 偏特化先声明数值 N，再声明类型 U
struct ArrayInfo<std::array<U, N>> {       // 匹配模式中 U 在前，N 在后
    static constexpr bool matched = true;
    using element_type = U;
    static constexpr std::size_t size = N;
};

using Info = ArrayInfo<std::array<double, 4>>;
static_assert(!ArrayInfo<int>::matched);
static_assert(Info::matched && Info::size == 4);
static_assert(std::is_same_v<Info::element_type, double>);
```

读代码时分两层看：

- **外层** `ArrayInfo<...>` 仍只接收一个类型实参，即完整的 `std::array<double, 4>`。这一层必须符合主模板的要求。
- **内层** 编译器用 `std::array<U, N>` 匹配这个类型，按模式中的位置推导出 `U = double`、`N = 4`。把声明顺序改成 `template<class U, std::size_t N>` 也得到相同结果。

偏特化仍须比主模板更特化，且自己的形参必须能从模式中推导。若额外声明一个没出现在模式里的 `class X`，编译器无法确定 X。仅把 `Container` 改名为 `U` 并写成 `ArrayInfo<U>`，没有增加约束，也不能构成合法偏特化。

### A. 函数模板从实参类型提取索引

**当编译器能从函数实参推导出全部所需的模板实参时，调用者可以省略整个 `<...>`。** 也可以显式指定前几个模板实参，让编译器推导其余部分。

```cpp
template<class T1, class T2>
constexpr auto f(T1 x, T2 y) { return std::pair{x, y}; }

static_assert(std::is_same_v<decltype(f(1, 2.5)), std::pair<int, double>>);
static_assert(f(1, 2.5) == f<int, double>(1, 2.5));
static_assert(std::is_same_v<decltype(f<long>(1, 2.5)), std::pair<long, double>>);
```

| 调用 | T1 | T2 |
|---|---|---|
| `f(1, 2.5)` | 推导为 int | 推导为 double |
| `f<int, double>(1, 2.5)` | 显式指定 int | 显式指定 double |
| `f<long>(1, 2.5)` | 显式指定 long，实参 1 转换为 long | 推导为 double |

前两行调用同一个函数模板实例。第三行说明显式指定类型可能改变实例化结果。显式模板实参从左往右填写，不能跳过第一个只填写第二个。因此设计接口时，通常把调用者必须指定的形参放在前面，把可推导的放在后面。下面的 `check_tuple_impl` 就采用这种顺序。

```cpp
namespace indexed {
template<class Tuple, class T, std::size_t... I>
consteval bool check_tuple_impl(std::index_sequence<I...>)
{
    return (std::is_same_v<std::tuple_element_t<I, Tuple>, T> || ...);
}

template<class Tuple, class T>
consteval bool check_tuple()
{
    using U = std::remove_cvref_t<Tuple>;
    return check_tuple_impl<U, T>(
        std::make_index_sequence<std::tuple_size_v<U>>{});
}

static_assert(check_tuple<const Types&, double>());
static_assert(!check_tuple<Types, long>());
static_assert(check_tuple<Types, float&>());
static_assert(!check_tuple<std::tuple<>, int>());
static_assert(check_tuple<std::array<int, 3>, int>());
} // namespace indexed
```

以 `check_tuple<const Types&, double>()` 为例：

1. 外层函数没有函数实参，调用方显式给出两个类型。去除外层限定后，`U = Types`。
2. `std::make_index_sequence<4>` 生成类型 `std::index_sequence<0, 1, 2, 3>`。末尾的 `{}` 构造一个该类型的临时对象，供函数调用使用。
3. 内层调用显式给出 `U, double`。形参模式 `std::index_sequence<I...>` 与临时对象的类型匹配，推导出四个非类型模板实参。索引编码在类型中，无需读取对象数据。
4. `tuple_element_t` 依次取出四个类型，折叠得到 `false || true || false || false`。空包上 `||` 的单位元为 `false`。

**为什么不能只写** `check_tuple_impl(seq)`？同一个长度为 4 的序列可以来自无数个 tuple，且没有携带查询类型。函数体里的 `tuple_element_t` 也不参与调用实参推导。

如果改用类模板传递序列，主模板必须接收全部三个输入。只写 `Impl<std::index_sequence<I...>>` 会让 Tuple 和 T 无处推导。

```cpp
template<class A, class B, class Seq>
struct Impl;  // 主模板只声明，A、B 与下面的 Tuple、T 无需同名

template<class Tuple, class T, std::size_t... I>
struct Impl<Tuple, T, std::index_sequence<I...>>
    : std::bool_constant<
          (std::is_same_v<std::tuple_element_t<I, Tuple>, T> || ...)> {};

static_assert(Impl<Types, double, std::make_index_sequence<4>>::value);
```

### B. 类模板直接提取元素类型

```cpp
template<class Tuple, class T>
struct Contains;

template<class T, class... Ts>
struct Contains<std::tuple<Ts...>, T>
    : std::bool_constant<(std::is_same_v<Ts, T> || ...)> {};

template<class Tuple, class T>
inline constexpr bool contains_v =
    Contains<std::remove_cvref_t<Tuple>, T>::value;

static_assert(contains_v<const Types&, const long>);
static_assert(!contains_v<Types, float>);
static_assert(!contains_v<std::tuple<>, int>);
```

这里直接匹配 `std::tuple<Ts...>`，省去了生成索引、再按索引取回类型的步骤。主模板只有声明，所以查询 `contains_v<int, int>` 会报错。若希望尽早发现调用方传错类型，这个行为很有用。

### C. 变量模板直接偏特化

```cpp
namespace direct {
template<class Tuple, class T>
inline constexpr bool raw_v = false;

template<class T, class... Ts>
inline constexpr bool raw_v<std::tuple<Ts...>, T> =
    (std::is_same_v<Ts, T> || ...);

template<class Tuple, class T>
inline constexpr bool contains_v = raw_v<std::remove_cvref_t<Tuple>, T>;

static_assert(contains_v<const Types&, double>);
static_assert(!contains_v<int, int>);
static_assert(!contains_v<std::array<int, 3>, int>);
} // namespace direct
```

**注意接口语义。** C 的主模板把所有未匹配输入映射成 `false`。因此“输入不受支持”和“支持但找不到”得到同一个结果。A 可以处理提供 `tuple_size` 和相应 `tuple_element` 的类型，包括 `pair` 和 `array`。B、C 只匹配 `std::tuple`。

## 3. 不构造 tuple，函数也能解包类型

```cpp
struct NoDefault { NoDefault() = delete; };

template<class T, class... Ts>
consteval bool tagged_contains(std::type_identity<std::tuple<Ts...>>)
{
    return (std::is_same_v<T, Ts> || ...);
}

using Book = std::tuple<NoDefault, int>;
static_assert(tagged_contains<int>(std::type_identity<Book>{}));
```

构造的是类型标签 `std::type_identity<Book>`。即使 `Book{}` 不合法，标签仍能构造。这里和传递 `index_sequence` 的思路相同，都通过实参类型传递编译期信息。

## 4. 函数调用时，T 究竟是什么？

假设 `int x = 0; const int cx = 1; int a[3]{};`。表中每格写的是 **T**，最后一列专门列出引用折叠后的形参类型。

| 实参表达式 | `f(T)` | `f(T&)` | `f(const T&)` | `f(T&&)` 转发引用 | 最后一种的形参类型 |
|---|---|---|---|---|---|
| `x` | int | int | int | int& | int& |
| `cx` | int | const int | int | const int& | const int& |
| `42` | int | 无法绑定 | int | int | int&& |
| `std::move(cx)` | int | 无法绑定 | int | const int | const int&& |
| `a` | int* | int[3] | int[3] | int(&)[3] | int(&)[3] |

- 按值推导忽略顶层 cv，数组和函数发生退化。`const int*` 的底层 const 仍会保留。
- 引用形参保留数组边界。通过 `T(&)[N]` 可以同时推导类型与长度。
- 当 `T&&` 中的 T 是该函数模板待推导的无 cv 类型参数时，左值会让 T 推导为左值引用。引用折叠中只有 `&&` 遇到 `&&` 才得到 `&&`。
- `const T&&` 以及 `Box<T>` 中使用已确定的类模板参数 T 的 `void put(T&&)` 都是普通右值引用。具名形参表达式是左值，转发时使用 `std::forward<T>(arg)`。

```cpp
template<class T> auto by_value(T) -> std::type_identity<T>;
template<class T> auto forwarding(T&&) -> std::type_identity<T>;
template<class T, std::size_t N>
constexpr std::size_t extent(T (&)[N]) { return N; }

inline const int cx = 1;
inline int a[3]{};
static_assert(std::is_same_v<decltype(by_value(a))::type, int*>);
static_assert(std::is_same_v<decltype(forwarding(cx))::type, const int&>);
static_assert(std::is_same_v<decltype(forwarding(std::move(cx)))::type, const int>);
static_assert(extent(a) == 3);
```

这里用 `decltype` 检查推导结果，函数调用处在未求值语境中，所以只有声明也足够。

## 5. 推导失败时先检查这四点

### 5.1 多处推导是否一致？

```cpp
template<class T>
constexpr T add(T x, T y) { return x + y; }

// add(1, 2.5);  // T 分别得到 int 和 double
static_assert(add<double>(1, 2.5) == 3.5);

template<class T>
constexpr T add_as_first(T x, std::type_identity_t<T> y) { return x + y; }

static_assert(add_as_first(1.5, 2) == 3.5);
```

推导不会自动为两个 T 寻找公共类型。显式指定 T 后，合适的隐式转换可以参与调用。也可以让第一个参数决定 T，第二个参数按已确定的类型转换。这样做有方向性，反过来传入浮点数可能损失精度。

| 写法 | 推导作用 |
|---|---|
| `std::type_identity<T>` | 类模板实例，能从对应标签推导 T |
| `std::type_identity_t<T>` | 展开为 `typename std::type_identity<T>::type`，此处的 T 位于非推导语境 |

### 5.2 模板参数是否只出现在非推导位置？

- `template<class T> T make();` 中，普通调用 `int i = make();` 无法从赋值目标反推 T，写成 `make<int>()`。
- `typename T::value_type` 中，嵌套名称说明符里的 T 无法唯一反推。多个容器都可拥有相同的元素类型。
- `std::array<int, N + 1>` 中，编译器不会解方程反推 N。可直接匹配长度 N，再到函数体或约束中处理算术关系。
- `f(Ts... xs, int last)` 的函数形参包位于非末尾，不能靠这个位置推导包。可以把固定参数放在前面。

### 5.3 花括号是否提供了可匹配的类型？

`f(T)` 通常无法从 `f({1, 2, 3})` 推导 T。可显式传 `std::array{1, 2, 3}`，或把形参写成 `std::initializer_list<T>`。数组引用形参也有专门的列表推导规则。

### 5.4 是否混淆了重载、偏序和偏特化？

```cpp
template<class T>
constexpr int classify(const T&) { return 0; }

template<class... Ts>
constexpr int classify(const std::tuple<Ts...>&) { return 1; }

static_assert(classify(42) == 0);
static_assert(classify(std::tuple{1, 2.0}) == 1);
```

这里先由 CTAD 得到 `std::tuple<int, double>`。两条函数模板都能匹配该对象，转换等级相同，函数模板偏序选出更特定的 tuple 重载。两条声明都是独立的函数模板。函数模板的显式全特化也不会作为一条独立重载参与竞争。

## 6. CTAD 和变量模板的边界

```cpp
template<class T>
struct Box {
    T value;
    constexpr explicit Box(T v) : value(v) {}
};

static_assert(std::is_same_v<decltype(Box{42}), Box<int>>);
static_assert(std::is_same_v<decltype(std::pair{1, 2.0}), std::pair<int, double>>);
```

`Box{42}` 通过构造函数形成的隐式推导指引确定 `Box<int>`。也可以编写显式 deduction guide。变量模板没有对应的实参推导机制。即使声明为 `template<class T> inline constexpr auto size_v = sizeof(T);`，`auto` 推导的是变量的类型，使用时仍要提供 `size_v<int>` 中的 T，除非它有默认值。

## 7. 面试时如何选型

| 需求 | 建议 | 原因 |
|---|---|---|
| 只检查 std::tuple 的元素类型 | 直接偏特化 | 类型包已经在模板实参里 |
| 同时支持 tuple、pair、array 或需要位置 | 函数 + index_sequence | 索引可以同时驱动取类型、取值和位置计算 |
| 返回类型，或为不同结构提供不同定义 | 类模板 + `_t` 别名 | 类模板负责匹配，别名简化调用 |
| 对外暴露布尔结果 | `inline constexpr bool ..._v` | 可用于 static_assert、if constexpr 和约束 |
| 既要运行时调用又要支持常量求值 | constexpr 函数 | consteval 限制立即调用，不能修饰变量 |

**最后一问：能否直接用 `template<template<class...> class C, class... Ts>` 匹配所有容器？** 它匹配的是类型模板参数列表。`vector<int>` 的模板实参还包含 allocator，`array<int, 3>` 又有非类型实参。先确定查询对象是模板实参、逻辑元素类型还是某个位置的元素，再决定如何解包。
