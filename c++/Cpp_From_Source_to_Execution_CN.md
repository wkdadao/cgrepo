# C++ 从源代码到运行｜编译、链接、ELF 加载与进程启动

> **面试题**　What happens between writing a C++ program and executing it? What happens before and after `main()`?
>
> **范围**　以 C++20、Linux x86-64、System V AMD64 ABI、GCC、GNU ld、glibc 为主。语言规则决定程序必须表现出什么行为，ABI 决定二进制接口，编译器、链接器和系统决定具体实现。文中的地址、寄存器和符号均有平台前提。

**先记住一个问题：执行 `add(1, 2)` 时，谁知道 `add` 在哪里？** 编译器只看声明就能检查调用。汇编器把未知的位移留给链接器。链接器可能算出目标，也可能生成一个跳板。动态链接器能在装载时或第一次调用时填入函数地址。开启跨文件优化后，整次调用甚至可能消失。

## 阅读路线

- **面试前 3 分钟**　[中文口述](#answer) → [五种结果](#lab) → [英文回答与追问](#interview)
- **看懂一条 call**　[翻译与编译](#compile) → [目标文件](#object) → [手算重定位](#link) → [动态绑定](#dynamic)
- **看懂共享库**　[PIC 与 PIE](#pic-pie) → [GOT 与 PLT](#got-plt) → [dlopen 与线程阻塞](#dlopen) → [预测、预取与数据依赖](#pic-cost)
- **看懂启动和退出**　[内核加载](#load) → [进入 main](#startup) → [构造与析构](#lifetime) → [CPU 执行](#cpu)
- **低延迟场景**　[首次缺页与 OOM](#memory) → [首笔订单延迟](#latency) → [故障定位](#debug) → [一手资料](#references)

<a id="answer"></a>

## 1. 面试第一轮怎么答

以普通的 Linux 动态链接程序为例，我会把它分成**构建、装载、运行**三个阶段。

> 构建时，预处理器展开头文件和宏，各翻译单元经过语义检查、优化和代码生成。汇编器生成带有机器码、符号及重定位记录的目标文件。链接器选择需要的定义，安排代码和数据的布局，修正能确定的引用，把仍依赖运行环境的部分记录在 ELF 中。
>
> 执行时，`execve` 让内核用新的程序映像替换当前进程映像。内核按程序头映射可加载段，准备初始栈。如果有 `PT_INTERP`，先执行解释器。常见的 `ld.so` 映射依赖库，完成必要的重定位和初始化，再把控制权交给主程序入口，通常是 `_start`。
>
> 启动代码和 C 运行库协作完成剩余初始化，调用 `main`。从 `main` 正常返回会先销毁它的自动对象，再进入正常退出流程，最后由内核回收进程资源。

### 一张表分清每一步交付了什么

| 阶段 | 谁负责 | 产物或状态 | 还没解决的事 |
|---|---|---|---|
| Preprocessing | 预处理器 | 处理头文件、宏和条件编译后的源码 | 表达式是否合法 |
| Compilation | 编译器前端、优化器、后端 | IR、汇编或直接生成目标代码 | 外部定义、最终布局 |
| Assembly | 汇编器 | 可重定位目标文件 `.o` | 跨文件引用应填什么值 |
| Linking | 链接器 | 可执行 ELF 或共享对象 | 运行时装载基址、部分动态符号 |
| Loading | 内核 ELF loader | 新地址空间、初始栈、初始指令地址 | 各依赖库的具体位置 |
| Dynamic linking | 用户态动态链接器 | 依赖图、运行时重定位、必要初始化 | 可能延迟绑定的函数 |
| Startup | CRT、libc、编译器生成的初始化代码 | 进入 `main` 所需的运行环境 | 按需初始化的对象 |
| Execution | CPU、应用、运行库、内核 | 执行用户逻辑 | 缺页、系统调用、调度等随时可能发生 |
| Termination | C++/C 运行库、内核 | 正常清理和退出状态 | 父进程通常还要回收退出状态 |

这里把流程拆开是为了说明职责。GCC 的四个构建阶段与 C++ 标准的翻译阶段不是一一对应关系。集成汇编器可以省去磁盘上的 `.s`，LTO 会把一部分优化与代码生成推迟到链接时。静态可执行文件也有运行库启动步骤。

<a id="lab"></a>

## 2. 同一行源码，五种执行结果

本例的 GCC 命令在 **x86-64、GCC 14.2.0、GNU ld 2.44、glibc 2.41** 上验证。使用空目录保存以下三个文件。后续命令均在该目录执行，汇编默认采用 AT&T 语法。

### 2.1 三个源文件

`add.hpp`

```cpp
#pragma once
int add(int, int);
```

`add.cpp`

```cpp
#include "add.hpp"
int add(int a, int b) { return a + b; }
```

`main.cpp`

```cpp
#include "add.hpp"
#include <cstdio>
int main() {
    const int n = add(1, 2);
    std::printf("sum=%d\n", n);
    return 0;
}
```

把结果传给 `printf`，这样即使编译器消掉函数调用，也必须保留可观察的输出。这里取值很小，不涉及有符号加法溢出。

### 2.2 逐步构建

```bash
# 预处理、编译到汇编、汇编到目标文件
g++ -std=c++20 -E main.cpp -o main.ii
g++ -std=c++20 -O2 -fPIE -fplt -S main.ii -o main.s
g++ -c main.s -o main.o
g++ -std=c++20 -O2 -fPIC -c add.cpp -o add.o

# A. 直接把两个目标文件放入同一可执行文件
g++ -pie main.o add.o -Wl,-z,lazy -o direct

# B、C. 同一个共享库，分别使用延迟绑定和立即绑定
g++ -shared -Wl,-soname,libsum.so -o libsum.so add.o
g++ -pie main.o -L. -lsum -Wl,-rpath,'$ORIGIN' -Wl,-z,lazy -o lazy
g++ -pie main.o -L. -lsum -Wl,-rpath,'$ORIGIN' -Wl,-z,relro,-z,now -o eager

# D. 让编译器从 GOT 取函数地址并间接调用
g++ -std=c++20 -O2 -fPIE -fno-plt -pie main.cpp -L. -lsum \
    -Wl,-rpath,'$ORIGIN' -o noplt

# E. 两个翻译单元都参与链接时优化
g++ -std=c++20 -O2 -flto -fPIE -pie main.cpp add.cpp -o lto
```

`-L.` 影响构建时的库搜索。单引号保护 `$ORIGIN`，让动态链接器按包含该路径的 ELF 对象所在目录展开。示例目录同时有 `.so` 和 `.a` 时，GNU ld 默认动态模式会优先选同目录里的 `.so`。实验应在自己控制的目录中进行。

```bash
for x in direct lazy eager noplt lto; do
    echo "=== $x ==="
    "./$x"
    objdump -dC --disassemble=main "$x"
    readelf -rWC "$x" | grep -F 'add(' || true
done
```

### 2.3 实际观察

五个程序都输出 `sum=3`，但机器码和绑定时机不同。

| 程序 | `main` 中与 `add` 有关的指令，节选 | `add` 的动态重定位 | 在本次构建中何时确定 |
|---|---|---|---|
| `direct` | `105e: call 1170 <add(int, int)>` | 无 | 链接时确定相对位移 |
| `lazy` | `106e: call 1030 <add(int, int)@plt>` | `JUMP_SLOT` | 默认环境中第一次调用时绑定 |
| `eager` | `106e: call 1030 <add(int, int)@plt>` | `JUMP_SLOT` | 加载时绑定 |
| `noplt` | `104e: call *0x2f6c(%rip)` | `GLOB_DAT` | 加载时填好 GOT 槽 |
| `lto` | `1054: mov $0x3,%esi` | 无 | 优化器已算出结果，直接传给 `printf` |

**最有价值的反例**：`lazy` 与 `eager` 的 `call` 机器码完全一样。只看 `objdump` 发现 `@plt`，无法判断第一次调用有没有解析开销。第 7 节会用动态标签和运行日志验证。

<a id="compile"></a>

## 3. 从头文件到机器指令

### 3.1 翻译单元、声明与定义

在传统头文件模型下，可以把一个 `.cpp` 及其递归包含、经过条件编译和宏展开的内容理解成一个翻译单元（translation unit，TU）。本例有两个 TU。两者都能看到 `int add(int, int);`，只有其中一个提供函数体。

- **声明**让调用点可以进行名称查找、重载决议和类型检查，并按调用约定准备参数。
- **定义**提供函数体。普通外部函数的调用者通常不需要看见函数体就能生成调用代码。
- **模板**若要隐式实例化，通常需要可达的模板定义。把定义放进头文件是常用做法。已知类型集合也可以用显式实例化配合 `extern template` 管理代码生成。

`#pragma once` 或 include guard 只在各自的预处理过程中防止重复包含。在头文件定义具有外部链接的普通非 `inline` 函数，两个 TU 依然可能各自生成一个强定义。

| 头文件写法 | 多个 TU 包含时应如何理解 |
|---|---|
| `int f(int);` | 可以重复声明，实际需要定义时由其他地方提供 |
| `int f(int x) { return x; }` | 普通外部函数多份定义违反 ODR，常见链接错误 |
| `inline int f(int x) { return x; }` | 满足 ODR 条件时允许跨 TU 定义，外部链接时仍是同一实体 |
| `static int f(int x) { return x; }` | 内部链接，每个 TU 有自己的实体 |
| `inline int counter = 0;` | C++17 起的 inline 变量，满足条件时可在头文件定义并共享同一实体 |

**追问：两个 TU 使用不同宏展开同一个 inline 函数，链接成功是否安全？** 如果得到的定义不满足 ODR，比如函数体 token 序列不同，程序可能 ill-formed, no diagnostic required。链接器合并了同名实体也不构成正确性证明。一处调用可能内联了版本 A，另一处走被保留的版本 B。

### 3.2 编译器内部的决策

| 层次 | 核心问题 | 本例体现 |
|---|---|---|
| Frontend | 代码在 C++ 中是否合法，究竟选哪个声明 | 解析出 `add(int,int)`，知道返回值为 `int` |
| Middle end | 哪些计算可以消除、移动或合并 | 若能看见函数体，可传播常量并折叠 `1+2` |
| Backend | 怎么按目标 ABI 生成指令 | 用 `edi/esi` 传两个整数，用 `eax` 返回 |
| Assembler | 如何编码指令，哪些值需要以后填写 | 把 `call` 编成 `e8` 加 4 字节位移，并登记重定位 |

GCC 常用 GIMPLE、RTL 等不同层次的中间表示。Clang 通常从 AST 生成 LLVM IR，再进入 LLVM 优化和目标代码生成。IR 保留的类型、别名、对齐和控制流信息会影响优化。

```bash
g++ -### -std=c++20 -O2 main.cpp add.cpp -o app 2>&1
g++ -std=c++20 -O2 -fdump-tree-optimized -c add.cpp -o inspect.o
# 如果安装了 Clang，可另外查看 AST 和 LLVM IR
if command -v clang++ >/dev/null; then
    clang++ -std=c++20 -Xclang -ast-dump -fsyntax-only add.cpp
    clang++ -std=c++20 -O2 -S -emit-llvm add.cpp -o add.ll
fi
```

`g++` 是驱动程序。`-###` 只打印计划运行的子命令，`-v` 会实际执行并输出详细信息。用 `g++` 完成最终链接还能带上合适的启动文件、标准库和编译器运行库。直接调用 `ld` 就需要自行处理这些依赖。

### 3.3 为什么 `-O2` 知道两个参数，却没算出 3？

普通分离编译时，`main.cpp` 只见到声明。名为 `add` 的函数完全可能记录日志、访问全局状态，甚至返回另一个值。单凭名称与签名，编译器没有依据把调用替换为 3。

LTO 让参与链接的翻译单元之间可以共享优化所需的信息。本例中优化器看到函数体和常量实参，最终只给 `printf` 传入 3。仅凭最终汇编可以确认调用消失，无法断言优化器内部各个 pass 的精确先后顺序。

- `inline` 有语言层面的多定义语义，优化器是否展开调用由成本模型等因素决定。
- `constexpr` 使函数有机会参与常量求值。普通运行时参数仍然可以走运行时调用。`consteval` 对立即调用有更强的常量求值要求。
- as-if rule 允许在满足抽象机可观察行为要求的前提下变换程序。越界、悬空对象、数据竞争等 UB 不能靠 `-O0` 下的偶然结果获得保证。
- LTO 也有边界。独立的共享库、符号抢占、不可见的函数体以及优化成本都可能限制消除调用。过度内联还可能扩大热代码的指令缓存占用。

<a id="object"></a>

## 4. 汇编器留下了哪些信息

### 4.1 符号表回答“叫什么，在哪里定义”

```bash
nm main.o
nm -C main.o add.o
readelf -sW main.o
objdump -drC main.o
```

```text
main.o:
0000000000000000 r .LC0
                 U add(int, int)
0000000000000000 T main
                 U printf

add.o:
0000000000000000 T add(int, int)
```

`U` 表示当前文件引用但没有定义。`T` 表示在代码区域定义的全局符号，`r` 表示局部只读数据符号。两个函数都显示 0，原因是它们各自从所属输入 section 的偏移 0 开始。不要把它读成两个函数的运行地址都是空指针。

`nm` 看到的原名是 `_Z3addii`。按这里使用的 Itanium C++ ABI，`_Z` 是前缀，`3add` 表示长度为 3 的名字，两个 `i` 代表两个 `int` 参数。`nm -C` 将它还原为可读形式。

**为什么头文件应同时被调用方和定义方包含？** 普通非模板函数的返回类型通常不进入这种名字编码。如果两边各自手写相同参数、不同返回类型的声明，链接器可能仍能匹配，调用双方却对返回寄存器或隐藏参数有不同理解。共享头文件让这类冲突更早暴露。

`extern "C"` 指定 C 语言链接，常用于稳定的 C 接口边界。它不会自动让 `std::string` 的布局、异常传播、分配器归属或不同编译器的 C++ ABI 互相兼容。

### 4.2 Section 是给谁看的

| 常见 section | 存什么 | 观察重点 |
|---|---|---|
| `.text`、`.text.startup` | 机器指令 | 多个输入代码节可以合并到同一输出代码节 |
| `.rodata`、`.rodata.str1.1` | 只读常量、字符串等 | 相同常量可能合并，常量也可能直接编码进指令 |
| `.data`、`.bss` | 可写数据、零填充区域 | `.bss` 常为 `SHT_NOBITS` |
| `.tdata`、`.tbss` | TLS 初始化模板和零填充部分 | 各线程有自己的实例 |
| `.symtab`、`.strtab` | 较完整的符号及字符串 | 发布时可剥离许多链接和调试信息 |
| `.dynsym`、`.dynstr` | 动态链接使用的符号及字符串 | 运行时需要的部分必须保留 |
| `.rela.text.startup` | 本例中调用点与常量引用的修正记录 | 链接器消费这些输入重定位 |
| `.rela.dyn`、`.rela.plt` | 常见的动态重定位表 | 动态链接器根据动态标签定位 |
| `.init_array`、`.fini_array` | 初始化及终止函数指针数组 | 一个入口可能负责多个 C++ 对象 |
| `.eh_frame`、`.gcc_except_table` | 栈展开信息、语言相关异常处理数据 | 栈展开信息也可服务于回溯 |
| `.debug_*` | DWARF 调试信息 | 通常无需映射进运行地址空间 |

`.o` 中有机器码并不意味着它已有完整可运行布局。常规 `ET_REL` 文件提供的是输入节、符号和修正要求。最终哪些字节会被映射、以什么权限映射，要看输出文件的程序头。

<a id="link"></a>

## 5. 链接器如何把 4 个零变成一次正确的调用

### 5.1 先选定义，再安排布局，最后修正引用

**符号解析（symbol resolution）**确定引用对应的定义。**布局（layout）**决定保留的节放在什么位置。**重定位（relocation）**根据引用类型和布局，把正确的值写入指令或数据，或者生成稍后由动态链接器处理的记录。实现可以交错执行这些步骤。

```bash
readelf -rWC main.o
objdump -drC main.o
objdump -dC --disassemble=main direct
objdump -dC --disassemble='add(int, int)' direct
```

从 `main.o` 到 `direct` 的实际节选如下。地址为十六进制。

```asm
# main.o 中 .text.startup 的节内偏移
   e: e8 00 00 00 00       call 13 <main+0x13>
      f: R_X86_64_PLT32    add(int, int)-0x4

# direct 中链接后的虚拟地址
105e: e8 0d 01 00 00       call 1170 <add(int, int)>
1063: 48 8d 3d 9a 0f 00 00 lea  0xf9a(%rip),%rdi
# ...
1170: 8d 04 37             lea  (%rdi,%rsi,1),%eax
1173: c3                   ret
```

第一行反汇编器把占位值 0 当成有效位移解码，才显示跳到下一条。看 `.o` 时要同时读重定位记录。

### 5.2 为什么加数恰好是 −4

x86-64 的 `E8 rel32` 共 5 字节。第 1 字节是 opcode，后面是 4 字节带符号位移。CPU 以**下一条指令的 RIP** 为基准，而 ELF 的 `P` 指向**被写入的字段起点**。

| 量 | 本例 | 含义 |
|---|---:|---|
| 指令起点 | `0x105e` | `e8` 所在位置 |
| `P` | `0x105f` | 要修正的四字节字段起点 |
| `A` | `-4` | 显式加数，将字段起点换成下一条指令位置 |
| 下一条 RIP | `0x1063` | `P + 4` |
| `S` | `0x1170` | 直接绑定到的函数地址 |

`R_X86_64_PLT32` 的通常公式是 `L + A - P`，`L` 为 PLT 项地址。在这里 GNU ld 可以把引用直接绑定到主程序内的定义，以 `S` 为目标，不必经过 PLT。

```text
disp32 = S + A - P
       = 0x1170 - 4 - 0x105f
       = 0x1170 - 0x1063
       = 0x10d
```

小端写入 `0d 01 00 00`。验证时反过来加，`0x1063 + 0x10d = 0x1170`。这也解释了为什么输入文件写着 `PLT32`，输出却是一条直接调用。

换成 `lazy`，下一条 RIP 是 `0x1073`，目标变为同一映像内的 PLT 项 `0x1030`。位移为 `-0x43`，32 位补码是 `0xffffffbd`，小端字节正好是 `bd ff ff ff`。此时链接器已经知道怎么抵达跳板，跳板最终去哪仍可留到运行时。

### 5.3 为什么 ASLR 不会破坏这条指令

假设 PIE 整体被加上装载偏移 `B`。同一映像内，目标和调用点一起移动。

```text
(B + 0x1170) - (B + 0x1063) = 0x10d
```

两边的 `B` 抵消了。不同共享对象的装载偏移可以独立变化，跨对象的最终地址通常需要额外机制。共享库的代码页尽量保持只读并可共享，把需要改写的地址集中放到数据区是 GOT 的重要动机。

| x86-64 常见类型 | 简化计算或动作 | 典型用途 |
|---|---|---|
| `R_X86_64_PC32` | `S + A - P` | RIP 相对数据引用等 |
| `R_X86_64_PLT32` | `L + A - P`，条件允许时直达定义 | 外部函数调用 |
| `R_X86_64_RELATIVE` | `B + A` | 映像内部绝对指针，通常无需按名查符号 |
| `R_X86_64_GLOB_DAT` | 写入解析出的符号地址 | GOT 数据槽或某些间接函数调用 |
| `R_X86_64_JUMP_SLOT` | 写入解析出的函数目标 | 经典 PLT 绑定 |

`REL` 将加数放在被修正的位置，`RELA` 在记录里显式保存加数。这里的 x86-64 样例使用 `RELA`。`rel32` 是有符号位移，范围约 ±2 GiB，超出编码范围时可能看到 `relocation truncated to fit`。

### 5.4 静态库的“静态”到底指什么

```bash
ar rcs libsum.a add.o
ar t libsum.a
g++ -pie main.o ./libsum.a -o archive
./archive
readelf -dW archive | grep NEEDED
```

`.a` 是目标文件归档。传统 GNU ld 遇到归档时按当前未解决的引用提取需要的成员。本例主程序需要 `add`，因此提取 `add.o`。`printf` 等仍可依赖动态 libc。**静态引入一个库和生成全静态程序是两个不同决定。**

- 仅把归档放在 `main.o` 前面，传统 GNU ld 可能在尚无 `add` 需求时跳过它。不同链接器的回溯策略有差异。
- 多个归档循环引用时，可调整架构，或将有关库放进 `-Wl,--start-group ... -Wl,--end-group` 反复搜索。
- 只靠全局构造注册的插件，若没有符号被引用，整个归档成员可能根本没被提取。优先提供显式注册入口，或对指定归档局部使用 `--whole-archive`，随后恢复 `--no-whole-archive`。
- 成员提取与节垃圾回收是两层机制。`-ffunction-sections -fdata-sections` 配合 `-Wl,--gc-sections` 可以让链接器更细粒度地剔除不可达内容。

<a id="load"></a>

## 6. 输入 ./direct 后，内核做了什么

### 6.1 进程与程序映像

Shell 常通过创建子进程再执行目标程序，也可能使用 `posix_spawn` 或直接 `exec`。成功的 `execve` 在当前进程中换入新映像，PID 保持不变，不返回原调用点。原有其他线程消失，旧映射被替换，标为 `FD_CLOEXEC` 的描述符会关闭，其他描述符通常继承。原程序的自动对象不会因此执行 C++ 析构。

```bash
readelf -hW direct
readelf -lW direct
readelf -SW direct
readelf -dW direct
```

| 观察视角 | 看哪个结构 | 回答的问题 |
|---|---|---|
| 文件身份 | ELF header | 架构、类型、入口、各表在哪里 |
| 链接视角 | Section header table | 哪些是代码、符号、调试或重定位信息 |
| 运行视角 | Program header table | 哪些范围要映射，权限如何，解释器在哪里 |
| 动态链接视角 | `PT_DYNAMIC` 指向的动态表 | 依赖、字符串表、符号表、重定位表、初始化信息在哪里 |

`ET_REL` 常用于目标文件，`ET_EXEC` 常用于传统非 PIE 可执行文件，`ET_DYN` 既可表示共享库，也可表示 PIE。不能只看 `DYN` 就断言文件不能运行。结构有效的程序即使去掉 section header table，仍可能依靠 program headers 和动态标签运行。

### 6.2 读懂一个真实的 LOAD

本例 `direct` 的入口字段是 `0x1080`。解释器为 `/lib64/ld-linux-x86-64.so.2`。四个可加载段节选如下。

| 文件偏移 | 虚拟地址 | 文件字节数 | 内存字节数 | 权限 | 包含内容举例 |
|---:|---:|---:|---:|---|---|
| `0x0000` | `0x0000` | `0x628` | `0x628` | R | 动态符号、重定位 |
| `0x1000` | `0x1000` | `0x17d` | `0x17d` | R E | `.plt`、`.text` |
| `0x2000` | `0x2000` | `0x118` | `0x118` | R | `.rodata`、`.eh_frame` |
| `0x2dd0` | `0x3dd0` | `0x248` | `0x250` | RW | 初始化数组、GOT、`.data`、`.bss` |

最后一个段的 `p_memsz - p_filesz = 8`，尾部 8 字节由装载语义保证初始为零。本例 `.bss` 正好为 8 字节。一般情况下还可能包含对齐填充。**零填充区域可以占虚拟空间，而不用在文件中存放等量的零。**

另一个常见误区是把虚拟地址直接当文件偏移。在最后一段中，虚拟地址 `0x4008` 对应文件偏移 `0x2dd0 + (0x4008 - 0x3dd0) = 0x3008`。公式只对文件提供内容的范围有效，零填充尾部没有相应文件字节。

内核按页建立映射，程序头描述的是逻辑字节范围。`PT_GNU_RELRO` 覆盖的部分区域还可在动态重定位以后变成只读。进程的 `/proc/<pid>/maps` 行数不必等于 `PT_LOAD` 数量。

### 6.3 谁执行第一条用户态指令

```mermaid
flowchart TD
    A["execve 换入新映像"] --> B["映射主程序并准备初始栈"]
    B --> C{"有 PT_INTERP 吗"}
    C -->|有| D["从解释器入口执行"]
    D --> E["映射依赖并执行必要重定位"]
    E --> F["主程序入口，通常为 _start"]
    C -->|无| F
    F --> G["运行库初始化与 main"]
```

`PT_INTERP` 指向一段保存解释器路径的文件内容。这里的解释器就是动态链接器 `ld-linux-x86-64.so.2`，它自己也是一个有 `e_entry` 的 ELF 文件。内核把两者映射进**同一个进程**，首条用户态指令来自解释器的装载偏移加上**解释器自己的** `e_entry`。解释器完成启动工作后，把控制权交给主程序入口。两次跳转都不需要另起进程。

内核在初始用户栈上提供 `argc`、`argv[]`、空指针、`envp[]`、空指针和辅助向量（auxiliary vector，auxv）等。动态链接器借助这些信息找到主程序和系统参数。

| 辅助向量项 | 用途 |
|---|---|
| `AT_ENTRY` | 主程序经装载调整后的入口地址 |
| `AT_BASE` | 解释器的装载基址 |
| `AT_PHDR`、`AT_PHNUM` | 主程序程序头表的内存地址及条目数 |
| `AT_PAGESZ` | 系统基本页大小 |
| `AT_RANDOM` | 指向内核提供的随机字节 |

动态程序的第一个用户态 RIP 通常落在解释器。主程序的 `e_entry` 对应其自身入口，PIE 还要加装载偏移。`main` 的地址又是第三个概念。本例 `_start` 为 `0x1080`，`main` 为 `0x1050`，函数在文件里的先后顺序不能说明执行顺序。


```bash
LD_SHOW_AUXV=1 ./direct | grep -E 'AT_ENTRY|AT_BASE|AT_PAGESZ|AT_PHDR'
```

一次运行中 `AT_ENTRY = 0x5629530bf080`，减去 `0x1080` 得到主程序装载偏移 `0x5629530be000`。同次运行的 `AT_BASE = 0x7f18b6eb5000` 属于解释器。下次运行数值可以改变。

可在 GDB 中对照这两个入口。`starti` 停在第一条机器指令，`start` 通常已经到了 `main` 附近。

```text
$ gdb ./direct
(gdb) starti
(gdb) x/i $rip
(gdb) info proc mappings
(gdb) info auxv
```

在同一次调试中把 `AT_ENTRY` 的值代入 `tbreak *地址`，再执行 `continue` 和 `x/i $rip`。两处入口的符号都可能显示为 `_start`，用地址所属映射区分。

<a id="dynamic"></a>

## 7. 动态链接器何时知道 add 的地址

### 7.1 先找库，再找符号

```bash
readelf -dW lazy | grep -E 'NEEDED|PATH|FLAGS'
readelf -dW eager | grep FLAGS
readelf -rWC lazy
objdump -dC -j .plt lazy
```

`lazy` 的 `DT_NEEDED` 列出 `libsum.so` 和 `libc.so.6`，`DT_RUNPATH` 为 `$ORIGIN`。`direct` 只列出 `libc.so.6`。源码是 C++，但没有用到需要额外 C++ 动态库提供的符号时，最终依赖可以很少。

对不含斜杠的库名，在普通 glibc 环境下，搜索会考虑没有 RUNPATH 时的 RPATH、`LD_LIBRARY_PATH`、RUNPATH、缓存和默认目录等。安全执行模式和特殊链接选项会改变规则。**RUNPATH 对当前对象的直接依赖生效**。若 `libsum.so` 还需要一个私有库，该库的查找不能简单依赖主程序的 RUNPATH 传递下去。

库文件找到了，还要按符号作用域、可见性及版本等规则找到定义。共享对象里默认可见的全局符号可能被其他定义抢占（interposition）。隐藏内部实现符号可以缩小导出面，也可能方便直接绑定。修改可见性之前要检查对外 ABI 和插件约定。

<a id="pic-pie"></a>

#### 7.1.1 PIC、PIE 和 ASLR 分别决定什么

**PIC（Position Independent Code）** 让同一份机器码适应不同的装载基址。设指令之后的 RIP 为 `B + 0x1036`，目标槽位在 `B + 0x4000`。两者相减时模块装载偏移 `B` 抵消，指令只需编码 `0x2fca`。因此代码页可以保持只读并由多个进程共享。数据区仍可保存绝对地址，也仍可能需要重定位。

**PIE（Position Independent Executable）** 把这种能力用于主程序。`ASLR`（Address Space Layout Randomization）是内核选择映射位置的策略。开启相关随机化后，PIE 主程序的基址可以随执行变化。非 PIE 主程序的地址通常固定，其依赖库和栈仍可随机化。

| 目标 | GCC 编译与链接选项示意 | 常见 ELF 类型 | 通常有 `PT_INTERP` 吗 |
|---|---|---|---|
| 普通共享库 | `-fPIC -shared` | `ET_DYN` | 无 |
| 动态链接的非 PIE 主程序 | `-fno-PIE -no-pie` | `ET_EXEC` | 有 |
| 动态链接的 PIE 主程序 | `-fPIE -pie` | `ET_DYN` | 有 |
| 静态非 PIE 主程序 | `-fno-PIE -static -no-pie` | `ET_EXEC` | 无 |
| 静态 PIE 主程序 | `-fPIE -static-pie` | `ET_DYN` | 无，启动代码可自重定位 |

`-fPIC` 和 `-fPIE` 控制代码生成。前者适合共享库，也可链接进主程序，后者允许编译器利用主程序的符号绑定规则。共享库里的默认可见定义可能被抢占，主程序自身定义通常可以直接引用。`direct` 与 `lazy` 都是 PIE，只有后者依赖 `libsum.so`。仅凭一次直接调用也无法判定整个程序是否静态链接。

<a id="got-plt"></a>

#### 7.1.2 GOT 是地址表，PLT 是跳转代码

| 对比 | GOT（Global Offset Table） | PLT（Procedure Linkage Table） |
|---|---|---|
| CPU 做什么 | 读取槽中的指针 | 执行跳转指令 |
| 常见节名 | `.got`、`.got.plt` | `.plt`、`.plt.sec` |
| 使用者 | 外部数据访问、函数指针和函数调用 | 需要跳板的函数调用 |
| 绑定后发生什么 | 相关槽保存已解析的地址 | 传统 x86-64 PLT 指令保持不变 |

假设共享库还引用了可被抢占的 `extern int price`。下面三种访问方式各自独立，采用 AT&T 语法。

```asm
# 读取变量。第一次取指针，第二次才取 int
movq price@GOTPCREL(%rip), %rax
movl (%rax), %eax

# lazy / eager 中的函数调用。跳板再读 GOT
call _Z3addii@PLT

# noplt 中的函数调用。直接从 GOT 取目标
call *_Z3addii@GOTPCREL(%rip)
```

`GLOB_DAT` 常用于加载时写入地址，`JUMP_SLOT` 常对应 PLT 调用，可立即或延迟绑定。判断时以最终产物的重定位和指令为准，链接器有时能把间接访问改成直接访问（relaxation）。

### 7.2 跟踪第一次调用

本例 `lazy` 的 PLT 关键指令如下。启用 CET、使用不同链接器或其他体系结构，布局可能变化。

```asm
1030: jmp  *0x2fca(%rip)     # 读取地址 0x4000 处的指针并跳转
1036: push $0x0              # 本例的重定位索引
103b: jmp  1020              # 公共 PLT 入口
```

1. `main` 的 `call` 保存返回地址，然后抵达 `0x1030`。
2. 第一条 `jmp` 使用下一条 RIP 算出 `0x1036 + 0x2fca = 0x4000`。这是**槽的位置**，执行目标取决于**槽内的指针值**。
3. 默认延迟绑定时，尚未绑定的槽把执行流送回该 PLT 项的后半段。索引和公共入口帮助解析器找到对应的 `JUMP_SLOT` 记录及所属对象。
4. 动态链接器查找 `_Z3addii`，正常情况下更新对应槽，然后转入真正的函数。`add` 返回到原调用点的下一条指令。
5. 后续调用仍可经过 PLT，但第一条间接跳转就能到达已解析的函数。

**延迟绑定推迟的是部分符号解析。** 本例的 `libsum.so` 在启动时已经作为依赖被映射。运行中通过 `dlopen` 加载插件属于另一个时机。共享库已映射也不意味着每个代码页已经驻留。

这里的“第一次”按**调用方 ELF 对象中的重定位槽**理解。同一对象里多个调用点可以复用一个槽，另一个共享库调用同名函数可能有自己的槽。构造函数若先调用 `add`，绑定就可能早于 `main`。未走到的路径可能始终不绑定。普通外部数据引用通常在装载重定位时就要有可用地址。

| 事件 | 触发条件 | 对 `lazy` 的含义 |
|---|---|---|
| Loading | 启动依赖或显式请求加载 | 进入主程序前已映射 `libsum.so` |
| Binding | 立即重定位或第一次经过未绑定的 PLT 槽 | 决定何时把 `add` 的目标地址写入槽 |
| Demand paging | 访问尚无有效页表映射的页 | 解析器和目标代码都可能缺页，页已在文件缓存中也可能发生 minor fault |

### 7.3 两份反汇编一样，怎样证明绑定时机不同

```bash
for x in lazy eager; do
    echo "=== $x ==="
    LD_DEBUG=bindings "./$x" 2>&1 | grep -E 'transferring control|_Z3addii'
done
```

本次 glibc 日志去掉了 PID、路径和其他无关字段，保留事件顺序。

| 程序 | 较早事件 | 较晚事件 |
|---|---|---|
| `lazy` | transferring control 到主程序 | 绑定 `_Z3addii` 到 libsum.so |
| `eager` | 绑定 `_Z3addii` 到 libsum.so | transferring control 到主程序 |

`transferring control` 指转至主程序入口。仅靠这行日志不能精确标定 `main` 开始，本例结合源码和调用点才能说明 `lazy` 在 `main` 中首次调用时绑定。

- `-Wl,-z,now` 要求对相应 ELF 对象立即绑定。本例 `readelf -dW eager` 显示 `BIND_NOW` 及 `NOW PIE`。可用 `LD_BIND_NOW=1 ./lazy` 做进程级对照。检查实验环境是否已设置该变量。
- `-fno-plt` 在本例生成经 GOT 的间接调用，相关地址在加载时填好。省去 PLT 跳板仍可能有间接分支。
- `-Wl,-z,relro,-z,now` 是常见的 full RELRO 组合。链接器安排可保护区域，动态链接器完成所需写入后收紧相应页面权限。立即绑定与只读保护是两个机制。
- `LD_DEBUG` 很适合确认机制，日志会改变执行成本。收集延迟分布时关掉它。

<a id="dlopen"></a>

### 7.4 同一个 libsum.so，改为运行时选择

普通 `open()` 只返回文件描述符。`dlopen()` 请求进程内的动态链接器取得共享对象的句柄，必要时映射它和依赖、重定位并执行初始化函数。`dlsym()` 按名称查询地址。下面用第 2 节的原库做对照，另存为 `plugin.cpp`。

```cpp
#include <cstdio>
#include <dlfcn.h>

int main() {
    void* h = dlopen("./libsum.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        std::fprintf(stderr, "%s\n", dlerror());
        return 1;
    }
    dlerror();  // 清除旧错误
    void* p = dlsym(h, "_Z3addii");
    const char* err = dlerror();
    if (err || !p) {
        std::fprintf(stderr, "%s\n", err ? err : "null function address");
        dlclose(h);
        return 1;
    }
    using Add = int (*)(int, int);
    auto fn = reinterpret_cast<Add>(p);
    std::printf("sum=%d\n", fn(1, 2));
    return dlclose(h) == 0 ? 0 : 1;
}
```

```bash
g++ -std=c++20 -O2 plugin.cpp -ldl -o plugin
nm -D --defined-only libsum.so | grep _Z3addii
readelf -dW plugin | grep NEEDED
LD_DEBUG=libs ./plugin
```

从 `libsum.so` 所在目录运行，`./` 相对于当前工作目录。预期输出 `sum=3`。与 `lazy` 对照，`plugin` 没有直接链接 `-lsum`，启动依赖里也不应有它。缺库时 `lazy` 在进入主程序前失败，`plugin` 可以检查返回值并选择降级。示例沿用现有的 C++ 编码名，实际插件宜提供版本化的 `extern "C"` 入口并约定类型和对象所有权。查到符号并不验证函数签名。

- `RTLD_NOW` 要求在返回前完成必要的符号解析。`RTLD_LAZY` 允许推迟库内部分函数引用的绑定，仍会在本次加载时执行构造函数。`dlsym` 请求的入口在查询时解析。
- `RTLD_LOCAL` 默认不把该库的符号加入后续加载对象的全局查找范围。重复打开同一命名空间内已加载的库通常复用映射并增加引用计数。`dlclose` 减少引用，不能保证立即卸载。

### 7.5 一个线程加载库，其他线程会停吗

**常规 glibc 路径没有要求所有线程同时停下的步骤。** 区分当前线程同步做的工作、其他线程等待的锁，以及无需等待锁也可能发生的延迟波动。

| 现场 | 当前线程 | 对其他线程的影响 |
|---|---|---|
| 首次经过未绑定的 PLT 槽 | 进入解析器，`_dl_fixup` 查符号并通常回填槽 | 并发首次调用可能重复解析。部分依赖维护路径需要加载器锁，不能假定每次都加锁或全程无锁 |
| 管理线程首次 `dlopen` | 持有递归锁 `dl_load_lock` 的范围可覆盖新库构造函数 | 其他线程的 `dlopen`、`dlsym`、`dlclose` 可能等待。创建线程和动态 TLS 慢路径还可能涉及 TLS 同步 |
| 交易线程轮询 SPSC，调用已绑定函数 | 正常执行，无需每次重进解析器 | 仍可能受共享业务锁、缓存竞争或页表权限变更引起的跨核 TLB 失效影响。新增映射不必然触发 shootdown |

**一个真实可发生的死锁顺序**：线程 A 在 `dlopen` 中运行插件构造函数，启动 B 后立即 `join`。B 调用 `dlsym`，等待 A 持有的加载器锁。A 又在等 B 退出。递归锁只允许持锁线程自己重入。把启动和等待工作线程的逻辑移到 `dlopen` 返回后的显式初始化函数中，可以打破这条等待链。

这些锁名和路径属于 glibc 实现细节。排查生产问题时对照部署版本，在挂起现场检查所有线程栈，区分加载器、业务锁和 I/O 等待。

<a id="startup"></a>

## 8. 从 _start 到 main

### 8.1 谁把 main 当作函数调用

```bash
objdump -dC --disassemble=_start direct
```

本例 glibc 启动代码节选，省略了部分指令。

```asm
1080: xor  %ebp,%ebp
1082: mov  %rdx,%r9
1085: pop  %rsi
1086: mov  %rsp,%rdx
1089: and  $0xfffffffffffffff0,%rsp
# ... 栈参数和其他寄存器准备 ...
1094: lea  -0x4b(%rip),%rdi     # 1050 <main>
109b: call *0x2f1f(%rip)        # __libc_start_main 的 GOT 槽
10a1: hlt
```

| 指令 | 含义 |
|---|---|
| `xor %ebp,%ebp` | 清零帧指针，标记最外层栈帧边界 |
| `mov %rdx,%r9` | 保存动态链接器传入的终止回调，作为后续参数 |
| `pop %rsi` | 从初始栈取 `argc`，作为启动函数的第二个参数 |
| `mov %rsp,%rdx` | 此时栈顶指向 `argv[0]`，把 `argv` 作为第三个参数 |
| `and ...,%rsp` | 重新对齐栈，配合后续压栈满足调用约定 |
| `lea ...,%rdi` | 取 `main` 地址，作为启动函数的第一个参数 |
| `call *...` | 进入 `__libc_start_main`，正常流程不会返回到下一条 `hlt` |

常见的 PIE 启动文件为 `Scrt1.o`，传统非 PIE 常用 `crt1.o`。`crti.o`、`crtn.o` 等参与组织启动、结束相关代码。精确组合以 `g++ -###` 输出为准。

**容易答反的地方**：这里 `rdi` 是 `main` 函数指针，因为被调用者是 `__libc_start_main`。之后真正调用 `main(int, char**)` 时，`edi` 才承载 `argc`，`rsi` 承载 `argv`。寄存器的含义取决于当前调用边界。

### 8.2 谁初始化哪些对象

对这里的 glibc 动态程序，动态链接器先完成依赖映射、必要重定位、初始 TLS 准备等工作。主程序的 preinit 数组和依赖库的初始化可发生在主程序 `_start` 之前。随后 glibc 启动路径处理主程序常规初始化并调用 `main`。静态链接、其他 libc 和不同平台可能重新分配这些职责。

编译器通常生成初始化包装函数，把函数地址放入 `.init_array`，包装函数再调用构造函数，并可能通过 `__cxa_atexit` 注册析构。一个表项可以初始化多个对象，也可能完全不对应业务对象。不要按数组长度推断全局对象个数。

<a id="lifetime"></a>

## 9. 什么时候构造，什么时候销毁

### 9.1 先按 C++ 语义判断，再找 ELF 表现

| 例子 | 语言语义 | 常见实现 |
|---|---|---|
| 命名空间作用域 `int x;` | 零初始化 | `.bss` |
| `int y = 42;` | 常量初始化 | `.data` |
| `constinit int n = 7;` | C++20 要求静态初始化，之后仍可修改 | 可写数据 |
| `int z = read_config();` | 假设必须读运行时配置，需动态初始化 | 存储可先被清零，稍后运行代码写入 |
| 函数内 `static T t = make();` | 需要动态初始化时，首次控制流经过声明处完成 | 守卫变量和按需初始化代码 |
| `thread_local T t;` | 每线程独立实例，有线程存储期 | TLS 模板、每线程存储及可能的初始化包装函数 |

静态初始化包含常量初始化和零初始化。对静态存储期变量，能够常量初始化时执行常量初始化，否则先零初始化。所需的其他初始化属于动态初始化。编译器可在满足条件时提前某些初始化。**看到 `.bss` 只能说明初始存储特性，不能推出对象没有构造函数。**

### 9.2 跨翻译单元初始化顺序

同一 TU 内，普通有序动态初始化的非内联非模板变量通常按定义顺序处理。不同 TU 中没有建立适用顺序关系时，不应假设 A 的构造一定早于 B。inline 变量、模板实例、模块依赖和过早启动线程有额外规则。标准还允许部分非局部动态初始化延迟到进入 `main` 之后。

如果全局 `Gateway` 在构造时读取另一 TU 的 `Config`，它可能读到尚未动态赋值的标量。对尚未开始有效生命周期的类对象执行某些操作甚至会产生 UB。

**三种设计取舍**

1. 能静态算出的可写配置可用 `constinit` 检查，避免意外引入动态初始化。
2. 用函数局部 `static` 实现首次使用时构造。C++11 起并发进入时，其余执行流等待初始化完成。构造抛异常时后续可重试，初始化过程中递归重入同一声明是 UB。初始化成功并不保证后续读写线程安全。
3. 对低延迟服务，显式在 `main` 中按依赖顺序创建配置、内存池和网关，预热后再允许接单。这样能集中处理失败，也便于先停线程再按依赖逆序销毁。

### 9.3 用一个程序同时观察四种生命周期

保存为 `lifetime.cpp`。

```cpp
#include <cstdio>
#include <cstdlib>
struct Trace {
    const char* name;
    explicit Trace(const char* s) : name(s) { std::printf("+ %s\n", name); }
    ~Trace() { std::printf("- %s\n", name); }
};
Trace global{"global"};
void run() {
    static Trace once{"once"};
    Trace local{"local"};
}
int main(int argc, char**) {
    Trace frame{"frame"};
    if (std::atexit([] { std::puts("atexit"); }) != 0) return 1;
    run();
    run();
    if (argc > 1) std::exit(0);
}
```

```bash
g++ -std=c++20 -O2 lifetime.cpp -o lifetime
./lifetime
./lifetime exit
nm -C lifetime | grep -E 'guard|atexit|GLOBAL__'
readelf -x .init_array lifetime
```

| 正常从 `main` 返回 | 直接调用 `std::exit(0)` |
|---|---|
| `+ global` | `+ global` |
| `+ frame` | `+ frame` |
| `+ once` | `+ once` |
| `+ local`、`- local` | `+ local`、`- local` |
| `+ local`、`- local` | `+ local`、`- local` |
| **`- frame`** | **跳过 frame 的析构** |
| `- once` | `- once` |
| `atexit` | `atexit` |
| `- global` | `- global` |

`run()` 调两次，普通局部对象构造两次，静态局部对象只构造一次。两次 `run()` 都已经正常返回，所以两组 `local` 在两种模式下都销毁了。`frame` 在直接退出时仍活着，`std::exit` 不展开调用者栈，因而跳过它。

`global` 的初始化先于回调注册，`once` 的初始化晚于注册，因此此例中回调夹在两次静态对象析构之间。不能背成“先做全部析构，再做全部回调”。本次还能看到 `__cxa_guard_acquire/release/abort` 及 `__cxa_atexit`。守卫的 `abort` 用于撤销失败的初始化尝试，和 `std::abort()` 终止进程是两回事。

### 9.4 退出方式对 RAII 的影响

| 路径 | 自动对象 | 其他处理 |
|---|---|---|
| 从 `main` 返回或走到末尾 | 正常离开作用域，销毁 `main` 中相应对象 | 随后进入等效的 `std::exit` 流程，走到末尾等价于返回 0 |
| `std::exit` | 不对当前调用栈做正常展开 | 处理当前线程相应 TLS 对象、静态对象和 `atexit` 回调，刷新并关闭 C 流 |
| `std::quick_exit` | 不做正常栈展开 | 运行 `at_quick_exit` 回调，不做通常的静态对象清理 |
| `std::_Exit` | 不做正常栈展开 | 不运行常规退出回调，不依赖用户态缓冲刷新 |
| `std::abort`、SIGKILL | 无正常析构保证 | 异常终止，不能依赖应用清理 |
| 未捕获异常逃出 `main` | 不保证完成栈展开 | 调用 `std::terminate`，默认处理器通常调用 `abort` |

正常退出也不会替你安全地停止其他工作线程。后台线程若仍在使用日志器或内存池，静态析构可能与它们冲突。交易进程应安排停止接单、处理在途消息、停止并 join 工作线程，最后关闭依赖。内核收回地址空间和文件描述符并不保证应用队列已落盘，也不等同于交易对手已确认消息。


<a id="cpu"></a>

## 10. 到了 CPU，函数调用还剩什么

CPU 从进入用户态开始就执行机器指令。`main` 是语言和运行库约定的边界，硬件不会在这里切换到一种特殊的“C++ 模式”。

### 10.1 读懂一次 System V AMD64 调用

```asm
# direct 的 main，省略机器码列
1050: sub $0x8,%rsp
1054: mov $0x2,%esi
1059: mov $0x1,%edi
105e: call 1170 <add(int, int)>
1063: lea 0xf9a(%rip),%rdi
106a: mov %eax,%esi
106c: xor %eax,%eax
106e: call 1030 <printf@plt>
1073: xor %eax,%eax
1075: add $0x8,%rsp
1079: ret
```

- 普通整数、指针类参数在满足 ABI 分类条件时，依次使用 `rdi, rsi, rdx, rcx, r8, r9`。本例 `int` 只需对应低 32 位。浮点、聚合类型和隐藏返回指针有各自规则。
- `call` 把下一条指令的地址压栈后转移控制。常见情形下调用前栈指针需 16 字节对齐。压入 8 字节返回地址后，函数入口的 `rsp` 余 8，因此这里先减 8 以准备下一次调用。
- `add` 的 `lea (%rdi,%rsi,1),%eax` 用有效地址计算的语法表达加法，不从该地址读内存，也不修改算术标志。这个叶函数不需要独立的栈上局部空间。
- `mov %eax,%esi` 保存加法结果作为 `printf` 的第二个参数。随后第一次 `xor %eax,%eax` 设置 `al = 0`，告诉可变参数调用本次没有用向量寄存器传参。第二次清零则是 `main` 返回 0。
- `rbx, rbp, r12–r15` 属于被调用者保存寄存器。寄存器紧张时，值可能被溢出到栈上（spill）。没有 `push rbp` 并不说明不能回溯，仍可借助适当的 unwind 信息。

### 10.2 乱序执行、异常展开与可观察行为

现代乱序 x86 核心通常经历取指、预测、解码、重命名、调度、执行和按序退休。独立指令可以重叠，有真数据依赖的指令仍要等结果。一次调用的代价还取决于目标预测、代码局部性、寄存器保存以及它阻断了哪些优化。**按序退休不保证其他核心按同一时刻观察到所有写入**，跨线程正确性仍要根据 C++ 内存模型分析。

典型 Itanium C++ 异常 ABI 的常规抛出路径会先搜索匹配的处理器，再展开沿途栈帧并执行清理。`.eh_frame` 提供如何恢复调用者状态等信息，语言相关数据指示清理和处理器位置。所谓 zero-cost exceptions 描述的是正常路径避免逐层动态登记处理器的设计，仍有元数据、代码布局和抛出路径成本。异常越过 `noexcept` 边界可能触发终止，不能把它当作正常返回。

<a id="pic-cost"></a>

### 10.3 分支预测和预取能隐藏多少 PIC 成本

回到第 7 节的三条路径。先看最终指令，再判断增加的工作是否落在关键路径上。

| 指令路径 | CPU 可以提前做什么 | 剩余成本 |
|---|---|---|
| 本地 `movl price(%rip), %eax` | 直接计算相对地址 | PIC 与非 PIC 可能生成相同的指令 |
| `call add@plt` 后间接跳转 | 目标稳定时可预测目标，提前取指和推测执行 | 仍需读取真实目标并验证预测，跳板占用前端和分支资源 |
| 经 GOT 读 `price` | 预取可提高缓存命中率，乱序核心可穿插独立计算 | 第二次 load 的地址依赖第一次 load 的结果。两个 L1 命中仍有依赖链 |

因此，循环里的独立工作可能掩盖一次额外读取，逐笔串行决策却可能暴露这段延迟。编译器还可能把不变的 GOT 读取提到循环外。不能从源代码直接推算每笔多几个周期。

**对照方法**　比较第 2 节的 `eager` 和 `noplt` 时，先确认二者都已完成绑定，再用相同输入循环调用并消费结果，把 `printf` 放到计时区外。独立输入测吞吐，上一轮输出作为下一轮输入测依赖链，注意避免有符号溢出。比较 `direct` 与 `lto` 时要单独检查内联和常量折叠，不能把整个差值归给 PIC。

延伸阅读：[C++ Execution Model](./C%2B%2B%20Execution%20Model.md) · [对象生命周期与别名规则](./C%2B%2B%20对象生命周期与别名规则.md)

<a id="memory"></a>

## 11. 地址已经有效，为什么第一次访问仍会慢

### 11.1 把四个层次分开

| 层次 | 它回答什么问题 | 典型观察方法 |
|---|---|---|
| 虚拟映射 VMA | 这段地址属于哪种映射，允许哪些访问 | `/proc/<pid>/maps` |
| 驻留与页表 | 是否已有可用的物理页和满足访问的页表项 | `smaps`、缺页计数 |
| TLB | CPU 是否缓存了这次地址翻译 | 平台相关的 iTLB、dTLB 事件 |
| Cache | 需要的指令或数据是否在对应层缓存中 | 平台相关的缓存事件 |

**TLB miss 不一定产生 page fault。** 在 x86 上硬件可以遍历有效页表并补充 TLB。若找不到满足访问的翻译或权限，CPU 才可能触发页故障，由内核决定补页、执行写时复制、拒绝访问等。物理页已经驻留也可能发生轻微缺页，例如共享页首次写入触发 COW。

- **Minor fault** 通常不需要为这次缺页从存储设备读入页内容。例子包括匿名页首次写入、文件页已在页缓存但当前进程尚未建立相应映射。
- **Major fault** 涉及所需 I/O。执行冷文件中的代码也可能遇到，缺页并不限于堆。
- **Cache miss** 是另一条成本路径。即使没有缺页，访问远端 NUMA 节点仍可能比本地内存慢。

### 11.2 实测两轮写入同一块 32 MiB 内存

保存为 `faults.cpp`。这里直接使用匿名映射，减少分配器复用和构造函数带来的干扰。只写自己新建的测试区域，每个基本页写一个字节。

```cpp
#include <cstdio>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

int main() {
    constexpr size_t bytes = 32u * 1024 * 1024;
    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return 1;
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { std::perror("mmap"); return 1; }
    if (madvise(p, bytes, MADV_NOHUGEPAGE) != 0) std::perror("madvise");
    auto* buf = static_cast<volatile unsigned char*>(p);
    rusage r[3]{};
    for (int i = 0; i < 3; ++i) {
        if (i != 0)
            for (size_t k = 0; k < bytes; k += static_cast<size_t>(page))
                buf[k] = static_cast<unsigned char>(i);
        if (getrusage(RUSAGE_SELF, &r[i]) != 0) return 2;
    }
    for (int i = 1; i <= 2; ++i)
        std::printf("pass=%d minflt=%ld majflt=%ld\n", i,
                    r[i].ru_minflt - r[i-1].ru_minflt,
                    r[i].ru_majflt - r[i-1].ru_majflt);
    return munmap(p, bytes) == 0 ? 0 : 3;
}
```

```bash
g++ -std=c++20 -O2 -Wall -Wextra faults.cpp -o faults
getconf PAGESIZE
./faults
```

本次输出如下。

```text
4096
pass=1 minflt=8192 majflt=0
pass=2 minflt=0 majflt=0
```

`32 × 1024 × 1024 / 4096 = 8192`。第一轮写触发按需分配，第二轮复用已建立的页映射。`volatile` 在这里用于保留测试写入，不提供跨线程同步。`MADV_NOHUGEPAGE` 用于控制本实验的页粒度，失败会打印错误。实际计数可能受大页、运行库、其他线程和系统状态影响。它测量的是缺页次数，无法从中直接推出延迟节省了多少。

### 11.3 面试追问：new 已经成功，为什么还有 OOM Killer

先把 `new T` 拆成获取存储和初始化对象两件事。分配器可能复用已经驻留的内存，也可能通过 `brk`、`mmap` 等扩展虚拟地址空间。构造函数可能在 `new` 返回之前已经写入许多页。**“new 在 touch 前一定没有分配物理内存”这个前提过强。**

| 情形 | 失败发生在哪里 | 程序通常看到什么 |
|---|---|---|
| 地址空间不足、进程限制、映射数限制、提交检查拒绝等 | 申请存储阶段 | 分配器无法满足请求，普通 throwing `operator new` 在相应失败处理后通常抛 `std::bad_alloc` |
| 对象构造本身失败 | 已取得存储，正在初始化 | 构造异常传播，匹配的释放函数按规则回收相应存储 |
| 后续写入新页，系统或 cgroup 难以提供内存 | 缺页、内存回收或内存计费路径 | 可能经历回收、阻塞、触发 OOM 处理，受害进程可能被杀死 |
| 对无效地址或无权限区域写入 | 访问检查失败 | 常见为 `SIGSEGV`，应与物理内存压力区分 |

Linux 的 overcommit 策略影响内存承诺检查。模式 0 使用启发式检查，1 允许过量承诺，2 按提交限制执行更严格的检查。提交额度、实际驻留和 cgroup 限额是不同维度。即使宿主机还有空闲内存，某个 cgroup 仍可能触及自身上限。被 OOM killer 选中的也未必就是触发申请的进程。

`try/catch(std::bad_alloc&)` 处理不了 `SIGKILL`。排查时结合 `/proc/meminfo` 中的 `CommitLimit/Committed_AS`、进程的 `VmSize/VmRSS`、目标 cgroup 的 `memory.current`、`memory.max`、`memory.events` 和系统日志。单凭退出状态 137 无法证明发生了 OOM。

<a id="latency"></a>

## 12. HFT 场景：为什么首笔订单慢，后面都正常

假设 FX gateway 已经启动半小时，普通现货订单一直正常，首笔走到某条罕见拒单路径的请求突然很慢。先界定计时区间，例如从接收完整请求到生成拒单报文。把等待外部服务的时间单独记录，再去判断启动、内存或代码执行成本。

| 候选原因 | 应找的证据 | 有针对性的对照 | 不能据此保证什么 |
|---|---|---|---|
| 首次调用动态符号 | `JUMP_SLOT`、NOW 标签、独立复现时的绑定日志 | 对同一构建比较默认与 `LD_BIND_NOW=1` | 不会自动预热函数代码或业务状态 |
| 局部 static、TLS、按需建表 | 首次进入初始化函数、分配或锁等待 | 在实际工作线程提前初始化 | 主线程预热不覆盖每个线程的 TLS |
| 首次写缓冲区 | 对应线程缺页计数在首次处理增加 | 绑定目标 CPU 后，由将使用内存的 worker 在初始化期写入 | 取决于 NUMA 策略，预触页后也可能有 COW |
| 代码或数据工作集冷 | 缺页不增长，缓存、分支相关事件变化 | 重放相同分支和真实大小的输入，比较冷热状态 | 跑过一次不保证内容长期驻留缓存 |
| 首次记录异常日志 | 格式化、分配、文件打开、互斥或阻塞 I/O | 分段计时，预建日志资源，检查队列满时行为 | 异步日志也会出现背压 |
| 调度、IRQ、远端内存 | 时间线中有切换、迁移或不合预期的页分布 | 核对 CPU 绑定、IRQ 分布和 `numa_maps` | 绑核不能消除全部系统干扰 |

### 12.1 预分配、预触页、锁页和预热各自解决什么

- **Pre-allocation** 提前准备容量。`vector::reserve(n)` 不改变 `size()`，不能随后通过 `v[i]` 写到尚不存在的元素。应在有效对象或合法管理的原始存储范围内操作。
- **Pre-touch** 在数据可覆盖的初始化阶段，按未来访问模式触碰相应页。只读匿名零页可能仍留下首次写成本。已经承载业务数据的缓冲区不能随意逐页写零。
- **Memory locking** 成功后能降低相关页被换出的风险。检查 `mlockall` 返回值、`RLIMIT_MEMLOCK`、未来映射和线程栈扩展。`MCL_ONFAULT` 仍允许首次缺页。锁页也不能锁住 CPU cache 或 TLB。
- **Huge pages** 可增加一次 TLB 覆盖的地址范围。显式 HugeTLB 与 THP 的分配时机、预留和回退策略不同。评估大页收益时同时看内部浪费、NUMA 布局及延迟分布。
- **Warm-up** 在各工作线程用隔离输入覆盖常见及少见路径，包括首次构造、编码、风控失败和日志。隔离真实订单出口，避免测试消息产生交易副作用。不要用会改变真实风险状态的请求做盲目预热。

### 12.2 如何验证优化真的有用

1. 分开统计启动到 ready、每个进程第一次请求、每条业务路径第一次请求、稳态 p50/p99/p99.9。每次启动只有一个进程首样本，不能用一次长跑的稳态分位数代替。
2. 用多个新进程做配对试验，固定二进制、CPU、NUMA、输入、负载及依赖版本。重启进程不会自动清空系统文件页缓存。
3. 一次改变一个条件，例如立即绑定或预触页。用 `getrusage(RUSAGE_THREAD, ...)` 在 Linux 上做线程级对照，另行采集启动与稳态的 profile。
4. 再比较吞吐、尾延迟、启动时长和常驻内存。`-O3`、LTO、PGO 和 BOLT 可能改善热路径，也可能改变布局、增大代码或让低频路径退化。PGO 要检查训练流量是否覆盖罕见消息。
5. `-march=native` 可能生成部署机不支持的指令。生产构建应明确 CPU 基线，必要时做运行时分派，并检查真实产物的反汇编。

### 12.3 在线切换策略时，发布与回收分开处理

1. 管理线程先加载候选库、缓存入口、检查 ABI 并构造实例。失败时保留旧版本。工作线程上的 TLS 和罕见分支另行预热。
2. 把实例、函数表和库句柄作为同一版本管理。发布前完成初始化，读者在受保护的读区内取得版本。release/acquire 能保证初始化可见，不能证明旧读者已经退出。
3. 切换后等旧调用、排队回调和后台线程全部结束。可用覆盖所有读者的 epoch 或 QSBR 协议。先调用旧库提供的销毁函数，再释放句柄。仍有虚表、析构器或函数指针指向旧库时卸载，可能跳进已解除的映射。
4. 单独比较无加载、后台加载、实际切换三个时间窗的交易线程尾延迟。若无法证明安全回收，可在受控的内存预算内保留旧库到进程退出，或考虑独立进程切换。

<a id="debug"></a>

## 13. 从错误信息倒推故障阶段

| 症状 | 先查哪一层 | 第一项检查 |
|---|---|---|
| `fatal error: ... No such file or directory`，指向头文件 | 预处理 | `g++ -E`、`-I`、条件宏、生成头文件 |
| `no matching function` | 语言语义 | 候选重载、参数类型、模板约束 |
| `undefined reference` | 链接 | `nm -C` 比较定义、签名和归档顺序 |
| `multiple definition` | 链接与 ODR | 是否在头文件定义了普通外部实体 |
| 文件明明在，执行却报 `No such file or directory` | 内核装载 | `readelf -lW` 检查解释器路径，也检查脚本的 shebang |
| `error while loading shared libraries` | 动态装载 | `readelf -dW` 中的 NEEDED、RUNPATH 和依赖链 |
| `GLIBCXX_... not found` | 动态符号版本 | `readelf -VW` 比较所需及所提供的版本 |
| 第一次调用才报 `symbol lookup error` | 可能是延迟绑定 | 用 `LD_BIND_NOW=1` 复现，核对实际加载的库和导出符号 |
| 还没到 `main` 就崩溃 | loader 或初始化 | 看调用栈、共享库构造、静态依赖与初始化异常 |
| `Illegal instruction` | CPU 指令集或程序异常 | 对照故障 RIP 处的指令、CPU 特性和构建选项 |
| 退出时才崩溃 | 线程与析构顺序 | 检查后台线程是否仍使用已销毁对象 |

**工具选择**　`nm -C` 看普通符号，`nm -DC` 看动态符号。`readelf -h/-l/-S/-d/-r` 分别看文件头、程序头、节表、动态标签、重定位。`objdump -drC` 把未链接指令与修正记录放在一起看。只想检查未知二进制的直接依赖时，优先静态读取 `readelf -dW`，不要执行它。

<a id="interview"></a>

## 14. 英文口述与递进追问

### 14.1 约 90 秒英文回答

> I would split the lifecycle into build time, program loading, and execution.
>
> At build time, preprocessing handles includes and macros. The compiler checks each translation unit, optimizes it, and generates target code. The assembler produces an object file with machine code, symbols, and relocation records.
>
> The linker selects definitions, lays out code and data, and applies the relocations it can resolve. For example, a call to a function in another object file can become a direct PC-relative call. A call into a shared library may go through a PLT entry.
>
> On Linux, a successful execve replaces the current process image. The kernel maps the executable's loadable segments and prepares the initial stack. For a dynamically linked executable, control usually goes to the ELF interpreter first. It maps dependencies, performs the required relocations, and transfers control to the executable's entry point, typically _start.
>
> The startup code and the runtime arrange initialization and call main. Returning from main destroys its automatic objects and starts normal termination.
>
> In a latency-sensitive service, I would also distinguish symbol binding from page faults and first-use initialization. They can all affect the first request, but they require different measurements and fixes.

### 14.2 面试官继续追问时，先给一句结论

| Question | 回答要点 |
|---|---|
| Why can the compiler emit a call without the body? | 声明给出调用所需类型，符号和重定位记录把未知目标留给后续阶段。 |
| Does an undefined symbol in an object file indicate a bug? | 很常见。要看它是否在要求解析的阶段得到了兼容定义。 |
| Is every relocation a symbol lookup? | `RELATIVE` 通常只需要装载偏移和加数。 |
| Does a PLT entry imply lazy binding? | 看 NOW 标签和运行环境。`lazy` 与 `eager` 的同一条指令就是反例。 |
| Does static linking remove all relocation work? | 链接时仍有重定位，静态 PIE 等情形还可能在启动阶段自行重定位。 |
| Is main the first instruction? | 区分解释器入口、主程序入口以及 `main` 函数。 |
| Can an application fail before main? | 可以，解释器或依赖缺失、重定位错误、非局部初始化抛出未处理异常等都可能发生。 |
| Is a global object always constructed before main? | 区分静态与动态初始化，部分动态初始化可延迟。 |
| Why can a process have large virtual memory but small RSS? | 建立了映射不意味着每页已经驻留，典型例子是未触碰的大块匿名内存。 |
| Is a TLB miss a page fault? | 页表遍历成功就能继续。缺页需要另外处理不满足的地址翻译或权限。 |
| Does exit unwind the stack? | 直接 `std::exit` 不做调用栈的正常展开。从 `main` 返回会先离开其作用域。 |
| How would you prove a first-request latency hypothesis? | 先提出可测信号，再做单变量对照，区分一次性开销和稳态开销。 |

**白板自测**　遮住第 5 节，给出 `call` 起点 `0x105e`、机器码 `e8 0d 01 00 00`。先说出指令长度，再解小端位移，算出目标，最后解释 PIE 加载后结果为何仍正确。如果还能解释 `PLT32` 如何变成直接调用，就已经把编译器、链接器、加载器和 CPU 的职责连在了一起。

<a id="references"></a>

## 15. 一手资料与进一步阅读

以下链接用于核对规则和实现。C++ 链接指向滚动工作草案，具体版本差异应以所用标准版本为准。实验输出仅对应第 2 节所列工具链。

| 需要核对的内容 | 资料 |
|---|---|
| 翻译阶段、定义规则 | C++ 工作草案 [lex.phases](https://eel.is/c++draft/lex.phases)、[basic.def.odr](https://eel.is/c++draft/basic.def.odr) |
| 静态、动态及局部初始化 | [basic.start.static](https://eel.is/c++draft/basic.start.static)、[basic.start.dynamic](https://eel.is/c++draft/basic.start.dynamic)、[stmt.dcl](https://eel.is/c++draft/stmt.dcl) |
| main、正常终止及退出函数 | [basic.start.main](https://eel.is/c++draft/basic.start.main)、[basic.start.term](https://eel.is/c++draft/basic.start.term)、[support.start.term](https://eel.is/c++draft/support.start.term) |
| 编译驱动、LTO、位置无关代码 | GCC [Overall Options](https://gcc.gnu.org/onlinedocs/gcc/Overall-Options.html)、[Optimize Options](https://gcc.gnu.org/onlinedocs/gcc/Optimize-Options.html)、[Code Gen Options](https://gcc.gnu.org/onlinedocs/gcc/Code-Gen-Options.html) |
| 归档、绑定、RELRO | [GNU ld Options](https://sourceware.org/binutils/docs/ld/Options.html) |
| 调用约定、寄存器和重定位公式 | [System V AMD64 psABI](https://gitlab.com/x86-psABIs/x86-64-ABI)，重点看 Function Calling Sequence 与 Relocation |
| 名字编码、守卫变量、异常展开 | [Itanium C++ ABI](https://itanium-cxx-abi.github.io/cxx-abi/abi.html)、[Exception Handling ABI](https://itanium-cxx-abi.github.io/cxx-abi/abi-eh.html) |
| ELF 程序头和动态表 | [ELF gABI Program Loading](https://gabi.xinuos.com/elf/07-pheader.html)、[Dynamic Linking](https://gabi.xinuos.com/elf/08-dynamic.html)、[elf(5)](https://man7.org/linux/man-pages/man5/elf.5.html) |
| 内核换入映像及 auxv | [execve(2)](https://man7.org/linux/man-pages/man2/execve.2.html)、[getauxval(3)](https://man7.org/linux/man-pages/man3/getauxval.3.html)、[Linux binfmt_elf.c](https://codebrowser.dev/linux/linux/fs/binfmt_elf.c.html) |
| 动态链接与启动源码 | [ld.so(8)](https://man7.org/linux/man-pages/man8/ld.so.8.html)、[glibc dl-init.c](https://codebrowser.dev/glibc/glibc/elf/dl-init.c.html)、[x86-64 start.S](https://codebrowser.dev/glibc/glibc/sysdeps/x86_64/start.S.html)、[libc-start.c](https://codebrowser.dev/glibc/glibc/csu/libc-start.c.html) |
| PIE 与地址随机化 | [GCC Link Options](https://gcc.gnu.org/onlinedocs/gcc/Link-Options.html)、[Linux randomize_va_space](https://docs.kernel.org/admin-guide/sysctl/kernel.html#randomize-va-space) |
| 运行时加载与查找 | [dlopen(3)](https://man7.org/linux/man-pages/man3/dlopen.3.html)、[dlsym(3)](https://man7.org/linux/man-pages/man3/dlsym.3.html) |
| glibc 加载锁与构造函数 | [dl-open.c](https://codebrowser.dev/glibc/glibc/elf/dl-open.c.html)、[dlsym.c](https://codebrowser.dev/glibc/glibc/dlfcn/dlsym.c.html)、[dl-tls.c](https://codebrowser.dev/glibc/glibc/elf/dl-tls.c.html) |
| 延迟解析与依赖维护 | [dl-runtime.c](https://codebrowser.dev/glibc/glibc/elf/dl-runtime.c.html)、[dl-lookup.c](https://codebrowser.dev/glibc/glibc/elf/dl-lookup.c.html) |
| 缺页、锁页、测试接口 | [mmap(2)](https://man7.org/linux/man-pages/man2/mmap.2.html)、[madvise(2)](https://man7.org/linux/man-pages/man2/madvise.2.html)、[getrusage(2)](https://man7.org/linux/man-pages/man2/getrusage.2.html)、[mlock(2)](https://man7.org/linux/man-pages/man2/mlock.2.html) |
| 分配、OOM 与 NUMA | [malloc(3)](https://man7.org/linux/man-pages/man3/malloc.3.html)、[Overcommit Accounting](https://docs.kernel.org/mm/overcommit-accounting.html)、[cgroup v2](https://docs.kernel.org/admin-guide/cgroup-v2.html)、[NUMA Memory Policy](https://docs.kernel.org/admin-guide/mm/numa_memory_policy.html) |
