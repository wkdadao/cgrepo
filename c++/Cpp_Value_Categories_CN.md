# C++ 值类别速查与面试笔记

以 C++17 为基准。判断表达式时，先问它指代哪个对象，再看它能否按右值参与重载决议。

## 1. 三种基础类别，两种分组

每个表达式恰好属于一种基础类别。下表以普通对象表达式为例。

| 基础类别 | 表达式指明对象身份？ | 属于右值？ | 例子 |
| --- | :---: | :---: | --- |
| lvalue（左值） | 是 | 否 | `x`、`*p`、`++x` |
| xvalue（将亡值） | 是 | 是 | `std::move(x)`、`static_cast<T&&>(x)`（T 为对象类型） |
| prvalue（纯右值） | 否 | 是 | `42`、`x + 1`、`T{}` |

- **glvalue（generalized lvalue，广义左值）** = lvalue ∪ xvalue。求值能确定具体对象或函数的身份。
- **rvalue（右值）** = xvalue ∪ prvalue。两者都可以参与右值引用绑定，具体还要看类型和 cv 限定。
- **xvalue 是交集**。它指明一个允许复用资源的对象，至于对象何时销毁、资源是否真的被转移，要看后续操作。

例如 `int x = 42, y = 42;`，两个对象的值相等，身份不同。`std::move(x)` 和 `x` 指代同一个对象，值类别不同。`x + 0` 的结果也等于 42，但表达式没有指明这是 x 还是 y。

## 2. prvalue 到底产生什么？

prvalue（pure rvalue）可以为运算符计算操作数的值，也可以直接初始化结果对象。表达式本身不指明对象身份，结果对象有自己的身份。

| 代码 | 求值时发生什么 |
| --- | --- |
| `int n = 2 + 3;` | 内置加法算出值 5，用于初始化 n |
| `T t = T{};` | C++17 起，同类型的类 prvalue 直接初始化完整对象 t |
| `const T& r = T{};` | 引用需要绑定到对象，因此实质化一个临时对象 |
| `T&& rr = T{};` | 同样实质化临时对象。随后单独使用名字 rr 时，它是左值 |

### 直接构造与 NRVO

下面的完整程序可用 C++17 编译，即使拷贝和移动构造都被删除。

```cpp
struct Order {
    Order() = default;
    Order(const Order&) = delete;
    Order(Order&&) = delete;
};

Order make_order() { return Order{}; }

int main() {
    [[maybe_unused]] Order order = make_order();
}
```

这里仅构造一个 Order。常说的 guaranteed copy elision 在这个例子中由语言语义保证，关闭可选优化也成立。析构函数仍须可访问且未被删除。

若改成 `Order tmp; return tmp;`，返回的是具名局部对象，适用可选的 NRVO。即使编译器打算执行 NRVO，也必须有合法的后备构造路径。上面的 Order 不满足，因此这个改写无法通过编译。

### 临时对象实质化与生命周期

临时对象实质化转换（temporary materialization conversion）用 prvalue 初始化临时对象，产生指代该对象的 xvalue。

```cpp
// 以下声明位于函数体内
const Order& a = Order{};            // 临时对象活到 a 的生命周期结束
Order&& b = Order{};                 // 同样延长
const Order& c = std::move(Order{}); // 分号后 c 悬空，不能再用它访问对象
```

第三行中，临时对象先绑定到 std::move 的引用形参，存活到包含调用的完整表达式结束。函数返回的引用再绑定到 c，无法再次延长临时对象的生命周期。判断时要看绑定路径，仅看最终的引用类型不够。

## 3. 类型与值类别分开判断

```cpp
#include <string>
#include <utility>

void send(const std::string&);
void send(std::string&&);

void example() {
    std::string&& s = "FIX";
    send(s);             // 选择 const std::string&
    send(std::move(s));  // 选择 std::string&&

    const std::string t = "ACK";
    send(std::move(t));  // 选择 const std::string&
}
```

- s 的声明类型是右值引用。调用处的表达式 `s` 是 lvalue。
- `std::move(s)` 是 xvalue。std::move 只做转换，绑定到引用形参本身也不会转移资源。
- `std::move(t)` 保留 const，不能绑定到非 const 的 `std::string&&`。如果用它构造另一个 std::string，通常会调用拷贝构造。

## 4. 用 decltype 验证

对于这里的普通对象表达式，`decltype((expr))` 得到 `T&`、`T&&`、`T` 时分别对应 lvalue、xvalue、prvalue。额外的括号避开了未加括号的名字和成员访问的特殊规则。

```cpp
#include <type_traits>
#include <utility>

int by_value();
int& by_ref();
int&& by_rref();

int main() {
    int x = 1;
    int&& r = 2;
    static_assert(std::is_same_v<decltype(r), int&&>);
    static_assert(std::is_same_v<decltype((r)), int&>);
    static_assert(std::is_same_v<decltype((std::move(x))), int&&>);
    static_assert(std::is_same_v<decltype((++x)), int&>);
    static_assert(std::is_same_v<decltype((x++)), int>);
    static_assert(std::is_same_v<decltype((by_value())), int>);
    static_assert(std::is_same_v<decltype((by_ref())), int&>);
    static_assert(std::is_same_v<decltype((by_rref())), int&&>);
    static_assert(std::is_same_v<decltype(("FIX")), const char (&)[4]>);
}
```

decltype 的操作数不求值，这些检查不会修改 x，也不需要三个函数的定义。

## 5. 面试易错点

| 问题 | 判断依据 |
| --- | --- |
| glvalue 都能用内置 & 取地址吗？ | 不能。对普通 int，`&std::move(x)` 非法。位域即使是左值也不能取地址。 |
| 左值一定能赋值吗？ | 不能。const int 变量名是左值，但无法对它赋值。 |
| `&x` 指向已有对象，所以它是 glvalue 吗？ | 内置取地址表达式计算出指针值，属于 prvalue。解引用 `*(&x)` 才得到指代 x 的左值。 |
| 字面量都是 prvalue 吗？ | `42` 是 prvalue，字符串字面量 `"FIX"` 是包含结尾空字符的数组左值。 |
| `++x` 和 `x++` 的结论总成立吗？ | 表中按内置整数运算符判断。重载运算符要看实际返回类型。 |
| 返回局部变量时应该写 `return std::move(tmp);` 吗？ | 对符合 NRVO 条件的同类型局部对象，通常写 `return tmp;`。显式 move 会阻止 NRVO，未执行 NRVO 时语言已有隐式移动规则。 |

## 标准参考

以下链接指向持续更新的 C++ 工作草案。本文示例按 C++17 解释。

- [值类别 · basic.lval](https://eel.is/c++draft/basic.lval)
- [临时对象实质化 · conv.rval](https://eel.is/c++draft/conv.rval)
- [临时对象生命周期 · class.temporary](https://eel.is/c++draft/class.temporary)
- [拷贝消除与 NRVO · class.copy.elision](https://eel.is/c++draft/class.copy.elision)
- [decltype · dcl.type.decltype](https://eel.is/c++draft/dcl.type.decltype)
