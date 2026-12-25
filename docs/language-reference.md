# vLang 语言语法手册（第 1 版）

> **状态**：v0.4（对应 Phase 1–6 已实现特性，ABI v1）  
> **维护说明**：本文档作为 vLang（`.vl`）的正式语法与语义参考手册，随编译器演进持续维护。底层内存布局、引用计数细节与演进路线请一并参阅：
> - [ABI v1 规范](abi.md)
> - [内存模型（RC 与环回收）](memory-model.md)
> - [值类型与视图（`struct`/`union`/`span`/`enum`/`match`）](value-types.md)
> - [开发路线图](roadmap.md)

---

## 目录

1. [词法结构](#1-词法结构)
2. [类型系统](#2-类型系统)
3. [声明、绑定与条件编译](#3-声明绑定与条件编译)
4. [表达式与控制流](#4-表达式与控制流)
5. [函数、闭包与错误处理](#5-函数闭包与错误处理)
6. [面向对象、泛型、接口与运算符重载](#6-面向对象泛型接口与运算符重载)
7. [内存模型与并发](#7-内存模型与并发)
8. [模块系统与内置库](#8-模块系统与内置库)
9. [底层能力、C FFI 与 Freestanding](#9-底层能力c-ffi-与-freestanding)
10. [编译器驱动（`vlangc`）速查](#10-编译器驱动vlangc速查)
11. [附录：核心语法摘要（EBNF）](#11-附录核心语法摘要ebnf)

---

## 1. 词法结构

### 1.1 源文件与注释

- 源文件扩展名为 `.vl`（兼容旧版 `.l25`），使用 UTF-8 编码。
- 单行注释：`// ...`（至行尾）。
- 多行注释：`/* ... */`（不可嵌套；到达文件末尾未闭合会报词法错误）。

### 1.2 标识符与关键字

标识符匹配 `[a-zA-Z_][a-zA-Z0-9_]*`，区分大小写。

**保留关键字：**

| 分类 | 关键字 |
| --- | --- |
| 声明与结构 | `func` `extern` `export` `class` `struct` `union` `enum` `interface` `extends` `implements` `operator` `override` `import` `pub` `let` `const` `readonly` |
| 控制流 | `if` `else` `while` `for` `in` `break` `continue` `return` `match` `case` `default` `select` `defer` `try` |
| 并发与底层 | `spawn` `unsafe` `asm` |
| 对象与内存 | `this` `super` `new` `delete` `weak` `nil` `true` `false` |
| 基础类型 | `int` `i8` `i16` `i32` `i64` `isize` `u8` `u16` `u32` `u64` `usize` `float` `f32` `f64` `bool` `byte` `void` `string` |
| 编译期/反射 | `sizeof` `alignof` `offsetof` `typename` `fieldcount` `methodcount` `fieldname` `methodname` `invoke` |
| 属性与指令 | `@if` `@packed` `@align` `@section` `@link_name` |

> **上下文内置类型名**：`vector`、`map`、`deque`、`queue`、`channel`、`span`、`rawptr`、`atomic`、`mutex`、`rwlock` 以及 `condvar`、`once`、`cancel_token` **不是保留关键字**。仅当其后紧跟类型参数（如 `vector<int>`）或在类型位置上使用时才作为类型解析，因此可以安全地用作普通变量、字段或方法名（如 `let map = 3;`、`v.span()`）。
>
> **成员名可以用关键字**：方法名、字段名、接口方法名和命名实参只出现在 `.`、`func`、`let` 之后，因此可以使用上表中的基础类型名和大多数关键字，例如 `rect.union(other)`、`msg.int()`、`m.new`。变量、参数、函数和类型仍不能使用关键字，编译器会报“'int' 是关键字”。

### 1.3 字面量

#### 整数与浮点字面量

- 十进制：`0`、`42`、`1_000_000`（允许下划线 `_` 分隔）。
- 十六进制：`0xff`、`0xDEAD_BEEF`。
- 二进制：`0b1010_0110`。
- 八进制：`0o755`。
- 浮点数：`3.14`、`0.5`、`.25`、`1.`（默认推导为 `f64`/`float`，按上下文隐式适配）。

#### 字节字符字面量

- 单引号包裹单个字节，类型为 `byte`（即无符号 8 位整数 `u8`）：`'a'`、`'\n'`、`'\x1b'`、`'\0'`。
- 不支持多字节 UTF-8 字符放入单引号；多字节字符请使用 `string`。

#### 字符串与转义序列

- 双引号包裹：`""`、`"hello\n"`。
- 支持的转义序列：`\n`、`\t`、`\r`、`\0`、`\\`、`\"`、`\'`、`\xHH`（恰好两位十六进制数）。

#### 格式化字符串（f-string）

以 `f"` 开头，使用 `{expr}` 插值，字面量花括号写作 `{{` 和 `}}`：

```vlang
let s = f"id={id:04d} hex={val:08x} pi={3.14159:.2f} [{name:>8}] ch={'A':c}";
```

格式说明语法为 `{expr:[对齐][0][宽度][.精度][类型]}`：
- 对齐：`<`（左对齐）、`>`（右对齐）；默认数字右对齐，其余左对齐。
- 零填充：`0`（用于数字宽度填充）。
- 类型说明符：
  - 整数：`d`（十进制）、`x` / `X`（十六进制）、`o`（八进制）、`b`（二进制）、`c`（单字节字符）。
  - 浮点/数值：`f`（定点小数）、`e`（科学计数法）。
  - 字符串：`s`。

### 1.4 运算符与优先级

从高到低排列：

| 优先级 | 运算符 | 说明 |
| --- | --- | --- |
| 1（最高） | `()` `[]` `.` | 函数调用、下标、成员访问 |
| 2 | `-`（一元） `!` `~` `try` `new` | 取负、逻辑非、按位取反、错误传播、对象构造 |
| 3 | `*` `/` `%` | 乘、除、取余 |
| 4 | `+` `-` | 加、减（`string` 支持 `+` 拼接） |
| 5 | `<<` `>>` | 左移、右移 |
| 6 | `<` `<=` `>` `>=` | 大小比较（返回 `bool`） |
| 7 | `==` `!=` | 相等比较（返回 `bool`） |
| 8 | `&` | 按位与 |
| 9 | `^` | 按位异或 |
| 10 | `\|` | 按位或 |
| 11 | `&&` | 逻辑与（短路求值） |
| 12 | `\|\|` | 逻辑或（短路求值） |
| 13（最低） | `=` `+=` `-=` `*=` `/=` `%=` `&=` `\|=` `^=` `<<=` `>>=` | 赋值与复合赋值（作为语句） |

---

## 2. 类型系统

### 2.1 内置标量类型

| 类型 | 位宽与语义 | 说明 |
| --- | --- | --- |
| `i8` / `i16` / `i32` / `i64` | 8 / 16 / 32 / 64 位有符号整数 | 定宽有符号整数 |
| `int` | 32 位有符号整数 | `i32` 的常用别名 |
| `isize` | 指针宽度有符号整数（64 位平台为 64 位） | 索引/偏移 |
| `u8` / `u16` / `u32` / `u64` | 8 / 16 / 32 / 64 位无符号整数 | 定宽无符号整数 |
| `byte` | 8 位无符号整数 | `u8` 的别名，字符字面量与 `string` 索引返回此类型 |
| `usize` | 指针宽度无符号整数（64 位平台为 64 位） | 长度、大小、`sizeof`/`alignof`/`offsetof` 返回值 |
| `f32` / `f64` | IEEE-754 单精度 / 双精度浮点 | 定宽浮点 |
| `float` | 单精度浮点 | `f32` 别名 |
| `bool` | 布尔值（`true` / `false`） | 比较与逻辑运算结果 |
| `void` | 空类型 | 无返回值函数 |

显式标量转换使用函数调用风格：`i64(x)`、`u32(v)`、`f64(n)`、`usize(len)`、`byte(ch)` 等。

### 2.2 `const` 与 `readonly`

- `const`：编译期常量，必须用编译期可求值的表达式初始化，可用于数组长度、枚举值、`match` 分支与常量折叠。
- `readonly`：运行期只读，初始化后禁止重新赋值（可用于局部变量、参数、结构体/类字段以及 `span<readonly T>`）。
- 修饰符前置或后置均可：

```vlang
const MAX_BUF: usize = 1024;       // 顶层编译期常量
const LIMIT = 100;                 // 顶层常量类型推导

func demo(n: readonly i32) {
    let a: const i64 = 16;         // 前置写法
    let b: i64 const = a * 2;      // 后置写法
    let c: readonly i32 = n + 1;   // 运行期只读
    let d: i32 readonly = c;       // 后置写法
}
```

### 2.3 字符串（`string`）

`string` 是不可变的引用计数 UTF-8 字节串（底层以 `'\0'` 结尾，详见 [abi.md](abi.md)）。

- 支持 `==`、`!=`、`<`、`<=`、`>`、`>=` 按字节字典序比较。
- 支持 `+` 拼接与 `s[i]` 按字节索引（返回 `byte`，越界 panic）。
- 支持 `for c in s` 遍历每个 `byte`。
- 常用方法：

| 方法 | 说明 |
| --- | --- |
| `s.len()` | 字节长度 |
| `s.bytes()` | 返回 `span<readonly byte>`（零拷贝只读视图） |
| `s.trim()` | 去除首尾空白 |
| `s.split(sep)` | 按分隔符拆分为 `vector<string>` |
| `s.substr(start, len)` | 截取子串 |
| `s.find(sub)` | 查找子串首次出现的位置，未找到返回 `-1` |
| `s.contains(sub)` | 是否包含子串（`bool`） |
| `s.replace(old, new)` | 替换首次出现的 `old` |
| `s.to_upper()` / `s.to_lower()` | ASCII 大小写转换 |
| `s.char_at(i)` | 返回字节值，越界返回 `-1` |

从只读字节视图构造字符串：`string(byte_span)`（拷贝字节并追加 `'\0'`）。`string(...)` 只接受字节视图；把数字等值转成文字请用 f-string：`f"{x}"`。

### 2.4 定长数组（`[N]T`）

- 语法：`[N]T`，支持多维 `[M][N]T`，长度 `N` 必须为编译期常量。
- **值语义**：赋值与传参按值拷贝；若元素包含受管类型，编译器自动生成逐元素 retain/release。
- 越界访问触发运行时 panic。
- 未显式初始化时零初始化；支持列表字面量初始化：`let a: [4]i32 = [1, 2, 3, 4];`。
- 方法：`a.len()`、`a.span()`、`a.span(pos, count)`；支持 `for x in a`。

### 2.5 视图（`span<T>` 与 `span<readonly T>`）

`span<T>` 是 24 字节的**仅借用**连续内存视图（`{ ptr, len, owner }`，详见 [value-types.md](value-types.md)）：

- 构造来源：
  - `vec.span()` / `vec.span(pos, count)`
  - `arr.span()` / `arr.span(pos, count)`
  - `str.bytes()`（返回 `span<readonly byte>`）
  - `sub = s.span(pos, count)`（子视图，带边界检查）
  - `unsafe` 中 `ptr.as_span(len)`，或 `ptr.as_span(len, owner)`：`owner` 是持有这块内存的对象（如 `sys.Mapping`），视图会保留它
  - `sys.Mapping` 的 `m.bytes()`（`span<byte>`，持有该映射）
- 借用规则：
  - 可作为**函数参数**、**局部变量**和**函数返回值**，不可作为结构体/类字段或容器元素。
  - 返回的 `span` 不能指向本函数的局部内存（局部定长数组、按值传入或局部的 struct 里的数组、struct 方法中 `this` 的数组）；对调用结果，编译器认为它可能指向任何作为实参传入的 `span` 所指的内存。
  - `span<T>` 可隐式退化为 `span<readonly T>`，反之不行。
  - 编译器检查并禁止 `span` 指向生命周期更短的局部数组。
- 支持 `s[i]`（对 `span<readonly T>` 不可写入）与 `for x in s`。
- 方法表：

| 方法 | 说明 |
| --- | --- |
| `s.len()` / `s.empty()` | 元素个数 / 是否为空 |
| `s.span()` / `s.span(pos, count)` | 子视图（带边界检查） |
| `s.raw_ptr()` | 获取底层裸指针 `rawptr<T>`（须在 `unsafe` 块内调用） |
| `s.fill(x)` | 用 `x` 填充全部元素（仅限非 `readonly` 且不含受管字段的纯数据元素） |
| `s.copy_from(src)` | 将 `src` 全部元素按 `memmove` 拷贝到 `s` 起始处（`src.len() > s.len()` 时 panic） |
| `s.read_u16(off)` / `read_i16` / `read_u32` / `read_i32` / `read_u64` / `read_i64` | `span<byte>` / `span<readonly byte>` 小端序非对齐读取（带边界检查） |
| `s.write_u16(off, v)` / `write_i16` / `write_u32` / `write_i32` / `write_u64` / `write_i64` | `span<byte>` 小端序非对齐写入（带边界检查，拒绝 `readonly`） |

### 2.6 内置容器

内置容器均为**引用计数共享引用语义**，声明时自动初始化为空容器：

| 容器 | 构造方式 | 常用方法 |
| --- | --- | --- |
| `vector<T>` | `let v: vector<T>;`、`let v = [1, 2];`、`vector<T>(n)`、`vector<T>(n, fill)`、`vector<T>(span)` | `push(x)` `pop()` `get(i)` `set(i, x)` `v[i]` `len()` `cap()` `empty()` `reserve(n)` `resize(n[, fill])` `clear()` `front()` `back()` `insert(i, x)` `erase(i)` `span([pos, count])` |
| `map<K, V>` | `let m: map<K, V>;`、`map<K, V>()` | `set(k, v)` `get(k)` `m[k]` `contains(k)` `erase(k)` `len()` `empty()` `reserve(n)` `clear()` `keys()` |
| `deque<T>` | `let d: deque<T>;`、`deque<T>(n[, fill])` | `push_front(x)` `push_back(x)` `pop_front()` `pop_back()` `get(i)` `set(i, x)` `d[i]` `front()` `back()` `len()` `cap()` `empty()` `reserve(n)` `resize(n[, fill])` `clear()` |
| `queue<T>` | `let q: queue<T>;`、`queue<T>()` | `push(x)` `pop()` `front()` `back()` `len()` `cap()` `empty()` `reserve(n)` `clear()` |

### 2.7 布局查询（编译期常量）

```vlang
const SZ: usize = sizeof(MyStruct);
const AL: usize = alignof(MyStruct);
const OFF: usize = offsetof(MyStruct, field_name);
```

三者均在编译期求值为 `const usize`。

---

## 3. 声明、绑定与条件编译

### 3.1 文件顶层结构与程序入口

源文件由顶层声明组成，声明顺序不限（支持前向引用与跨文件引用）：
- `import ...;`
- `const NAME[: T] = expr;`
- `enum ...`
- `struct ...` / `union ...` / `class ...` / `interface ...`
- `extern "C" func ...;`
- `[export "C"] func ...`
- `@if(...) { ... }`

程序入口为 `func main()`（正常退出码 `0`）或 `func main() -> int`（返回进程退出码）。`main` 不接受参数，命令行参数通过 `os.args()` 获取。在 `--freestanding` 模式下，`main` 可省略（用于生成目标文件/内核模块）。

### 3.2 变量声明与多值解构

```vlang
let x = 42;                 // 类型推导
let y: i64 = 100;           // 显式类型
let z: int;                 // 默认零初始化（引用类型为 nil）
let a, b = pair();          // 多返回值解构
let _, err = os.stat(p);    // _ 丢弃不需要的值
```

- 在同一作用域内，`let a, b = ...` 允许复用已声明且类型一致的同名变量，但至少须包含一个新变量名。

### 3.3 条件编译（`@if`）

`@if(cond) { ... } else if ... else { ... }` 可用于文件顶层或函数语句块内，在解析期静态裁剪代码分支。

支持条件表达式：
- 标志判断：`@if(debug)`、`@if(!freestanding)`、`@if(a && b)`、`@if(a || b)`
- 字符串比较：`@if(os == "vos")`、`@if(arch != "x86_64")`

编译器内置标志：

| 标志名 | 说明 |
| --- | --- |
| `os` | `"vos"` / `"macos"` / `"linux"` / `"windows"` / `"unknown"` |
| `arch` | `"riscv64"` / `"aarch64"` / `"x86_64"` / `"unknown"` |
| `endian` | `"little"` |
| `target` | 完整目标 Triple 字符串 |
| `debug` | 是否传入 `-g` |
| `freestanding` | 是否传入 `--freestanding` |
| `no_alloc` | 是否传入 `--no-alloc` |

可通过 `-D NAME` 或 `-D NAME=VALUE` 传入自定义标志。

---

## 4. 表达式与控制流

### 4.1 赋值与复合赋值

- 普通赋值：`x = expr;`
- 多重赋值：`a, b = b, a;`（先求值右侧全部表达式，再依次写入左侧）
- 复合赋值：`+=`、`-=`、`*=`、`/=`、`%=`、`&=`、`|=`、`^=`、`<<=`、`>>=`

### 4.2 条件与循环

块语句（`if`、`while`、`for`、`match`、`select`、`spawn`、`unsafe`）末尾**无需分号**：

```vlang
if (a > 0) {
    println("pos");
} else if (a == 0) {
    println("zero");
} else {
    println("neg");
}

while (cond) { ... }

for (let i = 0; i < 10; i += 1) { ... }

for item in collection { ... }   // 支持 vector、deque、map(键)、string(byte)、array、span、channel
```

循环内支持 `break;` 与 `continue;`。

### 4.3 `enum` 与 `match`

#### 无负载整数枚举

```vlang
enum Color : u8 {
    Red = 1,
    Green = 2,
    Blue = 4
}

let c = Color.Red;
let ok = Color(2);   // 检查式整数转枚举
```

枚举成员必须使用限定名 `Color.Red` 访问。

#### 带负载标签枚举（Tagged Enum）

```vlang
enum Result {
    Ok(value: i64),
    Err(msg: string)
}

func inspect(r: Result) {
    match r {
        case Ok(v) { println("ok:", v); }
        case Err(msg) { println("err:", msg); }
    }
}
```

- 变体负载采用具名字段声明，构造时使用限定名加命名参数（如 `Result.Ok(value: 42)`）。
- `match expr { ... }` 支持匹配整数、枚举值、标签枚举变体解构绑定、多模式（`case A, B`）、`_` 丢弃绑定以及 `default` 默认分支。
- 匹配 `enum` 时编译器执行**穷举检查**：遗漏变体且无 `default` 分支时报错。

### 4.4 `defer`

`defer stmt;` 或 `defer { ... }` 在**当前词法块**离开时按**后进先出（LIFO）**顺序执行：

```vlang
func work(m: mutex<int>) {
    m.lock();
    defer m.unlock();
    // 无论通过正常结束、return、break、continue 还是 try 离开作用域，均会先执行 m.unlock()
}
```

- `defer` 体在 `return` 返回值计算完成后执行；`defer` 内部不可使用 `return` 或 `try`；`os.exit` 不会触发 `defer`。

---

## 5. 函数、闭包与错误处理

### 5.1 函数与返回值

```vlang
func greet(name: string) {                  // 省略返回类型表示无返回值（void）
    println("hello", name);
}

func divmod(a: int, b: int) -> (int, int) { // 多返回值
    return a / b, a % b;
}
```

- **重要规则**：省略 `-> T` 的函数与方法均返回 `void`，在其中返回数值属于编译错误。

### 5.2 函数值与闭包

- 函数类型写作 `func(T1, T2) -> R`（无返回值可写 `func(T1) -> void` 或 `func(T1)`）。
- **匿名函数**按**值捕获**外层变量，捕获的副本在多次调用之间保持状态：

```vlang
func make_counter(start: int) -> func() -> int {
    let n = start;
    return func() -> int {
        n += 1;
        return n;
    };
}
```

- **具名嵌套函数**按引用捕获外层变量，因此若其使用了外层变量，则不能作为函数值逃逸。
- 内置函数与 `extern "C"` 函数若需作为函数值使用，需用匿名函数包装一层（直接传给 C 回调的顶层 vLang 函数除外，见第 9.4 节）。

### 5.3 `error` 与 `try`

`error` 是内建类，提供 `message() -> string` 与 `kind() -> int`（默认返回 `0`，可通过继承重写）：

```vlang
import os;

func read_lines(path: string) -> (vector<string>, error) {
    let content = try os.read_file(path);   // 若返回非 nil error，立即向调用方返回默认零值与该 error
    return content.split("\n"), nil;
}
```

- `os` 与 `sys` 模块的错误用 `kind()` 分类，取值为 `os.Kind` / `sys.Kind` 的成员：`NOT_FOUND`、`EXISTS`、`PERMISSION`、`NOT_DIR`、`IS_DIR`、`NOT_EMPTY`、`INVALID`、`INTERRUPTED`（被信号打断）、`BROKEN_PIPE`、`NO_SPACE`、`WOULD_BLOCK`（非阻塞读写暂时没有数据）、`OTHER`。例如 `if (err.kind() == sys.Kind.WOULD_BLOCK) { break; }`。
- 多返回值必须先解构才能使用：`f() != nil`、`f() + 1` 或把它当作单个实参都是编译错误。
- `try expr` 要求所在函数以 `error` 作为唯一返回值或最后一个返回值。
- 调用返回 `error` 的函数却完全丢弃其返回值时，编译器会发出警告。

---

## 6. 面向对象、泛型、接口与运算符重载

### 6.1 类（`class`）与单继承

- `class` 始终为**堆上引用计数对象**，通过 `new ClassName(...)` 创建；未初始化的类变量为 `nil`，通过 `nil` 访问成员会触发带源码位置的运行时 panic。
- 构造函数与类同名，析构函数为 `~ClassName()`（在最后一个强引用释放时自动运行，顺序从子类到父类）。
- 单继承使用 `extends`：
  - 重写父类方法必须标注 `override`，且签名完全一致。
  - `super(...)` 若显式调用必须作为构造函数第一条语句；方法内可用 `super.method(...)` 调用父类实现。
  - 方法调用按动态类型虚表分发。

```vlang
class Animal {
    let name: string;
    Animal(n: string) { this.name = n; }
    func speak() -> string { return this.name; }
}

class Dog extends Animal {
    Dog(n: string) { super(n); }
    override func speak() -> string { return "woof: " + super.speak(); }
}
```

### 6.2 值类型结构体（`struct`）与联合体（`union`）

- `struct` / `union` 为**值语义**，按 C ABI 布局，直接构造无需 `new`，支持命名字段初始化与位置初始化。
- 支持 `@packed`（紧凑 1 字节对齐）与 `@align(N)`（指定最小对齐，须为 2 的幂）。
- `struct` 可包含受管字段（如 `string`、`class`），由编译器自动生成值拷贝与销毁代码；也可定义方法和实现 `interface`（用于泛型约束）。

```vlang
@align(16)
struct Vec3 {
    let x: f64;
    let y: f64;
    let z: f64;
    func len_sq() -> f64 { return this.x * this.x + this.y * this.y + this.z * this.z; }
}

let v = Vec3(x: 1.0, y: 2.0, z: 3.0);
```

### 6.3 泛型与接口（`interface`）

- 泛型函数、泛型类、泛型结构体均在编译期**单态化**，零运行时装箱开销。
- 类型参数可通过实参自动推导，无法推导时显式给出（如 `max<f64>(2, 1.5)`、`new Stack<string>()`）。
- `interface` 声明一组方法签名；`class` 或 `struct` 通过 `implements A, B` 声明实现，编译器校验全部方法与签名匹配。
- 泛型约束 `<T: Shape>` 允许在泛型体内调用 `Shape` 的方法并在实例化时校验类型参数。
- **接口类型作为值**（如 `let s: Shape = new Circle(1.0);`、`vector<Shape>`）：可持有任意实现了该接口的 `class` 对象引用并动态分发。`struct` 为值类型，可满足泛型约束 `<T: Shape>`，但不可直接装箱为接口值。

```vlang
interface Shape {
    func area() -> f64;
}

class Circle implements Shape {
    let r: f64;
    Circle(r: f64) { this.r = r; }
    func area() -> f64 { return 3.1415926535 * this.r * this.r; }
}

func total_area<T: Shape>(items: vector<T>) -> f64 {
    let sum = 0.0;
    for x in items { sum += x.area(); }
    return sum;
}
```

### 6.4 运算符重载

`struct` 与 `class` 可通过 `operator` 方法重载算术运算符 `+ - * / %`、一元取负 `-()` 以及下标 `[]` / `[]=`：

```vlang
struct Vec2 {
    let x: f64;
    let y: f64;
    operator +(o: Vec2) -> Vec2 { return Vec2(x: this.x + o.x, y: this.y + o.y); }
    operator -() -> Vec2 { return Vec2(x: -this.x, y: -this.y); }
    operator *(k: f64) -> Vec2 { return Vec2(x: this.x * k, y: this.y * k); }
}

struct Grid {
    let data: [16]f64;
    operator [](i: int) -> f64 { return this.data[i]; }
    operator []=(i: int, v: f64) { this.data[i] = v; }
}
```

- 依据左操作数类型分派；同一运算符可按不同参数类型重载多个版本（优先精确匹配，其次唯一隐式转换）。
- `a op= b` 自动复写为 `a = a op b`（要求结果类型与 `a` 相同）；同时定义 `[]` 和 `[]=` 时支持 `x[i] op= v`（左值及下标不可含函数调用）。
- 类的运算符可被继承，子类用 `override operator` 重写。
- 比较、逻辑、位运算与移位运算符不可重载。

### 6.5 运行时反射

对任意对象表达式支持动态类型反射：
- `typename(obj)` -> `string`
- `fieldcount(obj)` / `methodcount(obj)` -> `int`
- `fieldname(obj, i)` / `methodname(obj, i)` -> `string`
- `invoke(obj, method_name, args...)` -> 动态调用方法

---

## 7. 内存模型与并发

### 7.1 引用计数、弱引用与环回收

- 堆上受管对象（`class`、`string`、容器、`channel`、闭包）统一采用原子引用计数（RC），最后一个强引用离开作用域时立即执行析构并释放内存。
- `weak T` 用于打破循环引用（如子节点指向父节点），通过 `.get()` 升级为强引用（若目标已释放则返回 `nil`）。
- 强引用环由内置环回收器（Trial Deletion）在候选数达阈值、显式调用 `collect_cycles()` 或程序退出时回收。
- 内存诊断内置函数：`memory_stats()`、`live_objects()`、`live_bytes()`、`total_allocs()`、`total_freed()`、`total_collections()`、`cycle_threshold()`、`set_cycle_threshold(n)`、`collect_cycles()`、`pause_cycles()`、`resume_cycles()`。运行程序时设置环境变量 `VLANG_LEAK_CHECK=1` 可在退出时报告未释放对象。

### 7.2 `spawn` 与可共享类型检查

- `spawn { ... }` 启动并发任务，按值捕获外层变量（标量/数组/结构体拷贝，受管引用共享），`return;` 结束任务；主程序退出前自动等待全部 `spawn` 任务完成。
- **可共享（Shareable）编译期检查**：`spawn` 仅允许捕获线程安全的值：
  - 允许：标量、枚举、`string`、`channel<T>`、同步原语（`atomic`、`mutex`、`rwlock`、`condvar`、`once`、`cancel_token`），以及完全由它们构成的数组、结构体和元组。
  - `class` 对象仅当自身及所有子类的全部字段均为 `readonly` 且可共享时才可捕获（可变共享状态应放入 `readonly mutex<T>` 或 `readonly atomic<T>` 字段）。
  - 禁止直接捕获未同步的可变容器（`vector`/`map`/`deque`/`queue`）及函数值。
  - 在 `unsafe { ... }` 块内跳过此检查。

### 7.3 通道（`channel`）与 `select`

- `channel<T>`：无缓冲同步通道；`channel<T, N>`：容量为 `N` 的有缓冲通道。
- 方法：`send(v)`、`recv()`（支持 `let v, ok = ch.recv();` 区分通道已关闭且排空）、`close()`、`closed()`、`len()`、`cap()`、`empty()`。
- `select` 多路复用（可配合 `std.after(ms)` 实现超时）：

```vlang
select {
    case msg = ch.recv() { println("got:", msg); }
    case stop.done().recv() { println("cancelled"); }
    case std.after(100).recv() { println("timeout"); }
    default { println("non-blocking"); }
}
```

### 7.4 同步原语

声明即自动初始化为共享引用，可直接被 `spawn` 捕获：

| 类型 | 方法 |
| --- | --- |
| `atomic<T>`（整数、`bool`） | `load([order])` `store(v[, order])` `exchange(v[, order])` `compare_exchange(expected, desired[, order]) -> bool` `fetch_add/sub/and/or/xor(v[, order])`（非 `bool`） |
| `mutex<T>` / `mutex` | `lock()` `unlock()` `try_lock() -> bool` `get()` `set(v)` |
| `rwlock<T>` / `rwlock` | `lock()` `unlock()` `lock_shared()` `unlock_shared()` `try_lock()` `try_lock_shared()` `get()` `set(v)` |
| `condvar` | `wait(m)` `wait_for(m, ms) -> bool` `notify_one()` `notify_all()` |
| `once` | `call(f)` `done() -> bool` |
| `cancel_token` | `cancel()` `cancelled() -> bool` `cancel_after(ms)` `done() -> channel<bool>` |

- 原子内存序枚举：`memory_order.relaxed`、`memory_order.acquire`、`memory_order.release`、`memory_order.acq_rel`、`memory_order.seq_cst`（默认）。
- 锁不可重入：重复加锁、未持锁解锁或未持锁调用 `get()`/`set()` 会立即触发运行时 panic。建议搭配 `defer m.unlock();`。

---

## 8. 模块系统与内置库

### 8.1 多文件导入

- `import a.b;` 按顺序在当前文件目录、主程序目录、`-I <dir>` 指定的目录、环境变量 `VLANG_PATH` 中的目录（以 `:` 分隔）以及编译器旁的 `<prefix>/lib/vlang` 中查找 `a/b.vl`（或 `.l25`）。
- 通过末段名称访问导出符号：`b.fn()`、`new b.Type()`、`b.Enum.Val`。末段同名的两个模块用 `import a.b as c;` 起别名（`as` 只在这里有意义，不是关键字）。
- **可见性**：只有写了 `pub` 的顶层声明（`func`、`class`、`struct`、`union`、`enum`、`interface`、`const`、`extern`）才能在模块外使用；可见类型的字段与方法都可见。过渡期内使用非 `pub` 声明是警告，之后改为错误；`tools/migrate_pub.py` 给已有模块补上 `pub`。
- **测试**：`vlangc test [目录或文件...]` 运行 `*_test.vl` 中的 `func test_名字() -> error`（返回 `nil` 表示通过），每个测试在单独的进程里运行；测试文件不能有 `main`。内置模块 `testing` 提供 `expect`、`equal`、`ok`、`fail`，都返回 `error`，可以配合 `try`。
- **格式化**：`vlangfmt [-w | -l | --check] [文件或目录...]` 统一缩进与空格，保留换行和注释；格式化前后的词法单元必须一致，否则拒绝写入。
- **增量编译**：链接可执行文件时按源文件拆分模块，以各模块的 IR 为键缓存目标文件，只重新编译有变化的模块；缓存目录为 `--cache-dir`、`$VLANG_CACHE` 或 `~/.cache/vlang`，`--no-cache` 关闭。`-emit-interface` 输出各模块的接口元数据（JSON，`vlm` 格式第 1 版）。
- **语言服务器**：`vlangc lsp [-I 目录...]`（LSP，stdio）提供与编译器相同的诊断、悬停、跳转到定义、文档符号和补全；每次分析在子进程里运行前端，使用编辑器中未保存的内容。
- 允许模块间循环导入；被导入文件不可包含 `main`。

### 8.2 内置全局函数

- 输出：`print(args...)`、`println(args...)`、`eprint(args...)`、`eprintln(args...)`（参数间自动空格分隔，`error` 输出其消息）。
- 输入与解析：`readln()`（支持 `let line = readln();` 与 `let line, ok = readln();`）、`parse_int(s) -> (i64, error)`。

### 8.3 内置模块速查

| 模块 | 主要功能 |
| --- | --- |
| `std` | `clock_ms()`、`time()`、`format_time(ts, fmt)`、`sleep_ms(ms)`、`after(ms) -> channel<bool>`、`rand()`、`srand(seed)` |
| `os` | 环境（`args` `env` `set_env` `environ` `cwd` `chdir` `pid` `uid` `user_name` `group_name` `exit`）；文件（`read_file` `write_file` `append_file` `open` `stdin`/`stdout`/`stderr` `from_fd`，`File` 方法含 `read` `read_all` `readln` `read_into(span<byte>)` `write` `write_bytes(span<readonly byte>)` `seek` `flush` `is_terminal` `fd` `close`）；文件系统（`stat` `lstat` `exists` `is_dir` `list_dir` `mkdir` `remove` `rename` `chmod` `chown` `symlink` `link` `readlink` `set_times`）；进程与信号（`run` `output` `start` `pipe` `kill` `signals`）；终端（`terminal_size` `raw_mode` `restore_mode`） |
| `sys` | POSIX fd 底层封装：`read`/`write`（基于 byte `span`）、`close`、`ftruncate`、`fcntl`、`set_nonblocking`、`set_cloexec`、`ioctl`、`mmap`/`Mapping.unmap`、`poll`、`epoll_create`/`epoll_ctl`/`epoll_wait`、`memfd_create`/`add_seals`/`get_seals`、`eventfd`、`timerfd_create`/`timerfd_set`、`monotonic_ns`、Unix 域套接字（`unix_listen` `unix_connect` `accept` `socketpair` `send_fds` `recv_fds`） |
| `net` | TCP/UDP 套接字：`tcp_listen`、`tcp_accept`、`tcp_connect`、`tcp_send`、`tcp_recv`、`close`、`udp_socket`、`udp_bind`、`udp_sendto`、`udp_recvfrom` |

---

## 9. 底层能力、C FFI 与 Freestanding

### 9.1 `unsafe` 块

裸指针解引用/运算/转换、`addr_of`、内联汇编、以及跳过 `spawn` 共享检查等操作必须位于 `unsafe { ... }` 块内。

### 9.2 裸指针（`rawptr<T>`）与 `addr_of(x)`

- 构造：`rawptr<T>(addr_usize)`、`rawptr<U>(other_rawptr)`、`span.raw_ptr()`、`addr_of(x)`。
- `rawptr<T>` 方法（均须在 `unsafe` 内调用）：

| 方法 | 说明 |
| --- | --- |
| `p.addr() -> usize` | 转为无符号地址整数 |
| `p.offset(n: isize) -> rawptr<T>` | 按元素大小偏移 `n` 个元素 |
| `p.add_bytes(n: isize) -> rawptr<T>` | 按字节偏移 `n` 字节 |
| `p.read() -> T` / `p.write(v: T)` | 内存读写 |
| `p.volatile_read() -> T` / `p.volatile_write(v: T)` | 易失内存读写（MMIO/设备寄存器） |
| `p.as_span(len: usize) -> span<T>` | 将裸指针与长度包装为 `span<T>` |
| `p.as_span(len: usize, owner) -> span<T>` | 同上，视图保留 `owner` 对象的一个引用，可以返回 |

- `addr_of(x)`：在 `unsafe` 内取局部变量、结构体字段（`v.field`）、定长数组或数组元素（`a[i]`）的地址，返回 `rawptr<T>`。仅支持值类型（标量、无负载枚举、`rawptr`、`struct`/`union`、定长数组），不可对临时表达式取址。

### 9.3 内联汇编（`asm`）

在 `unsafe` 块内使用 LLVM 风格内联汇编：

```vlang
unsafe {
    asm("nop", "");
}
```

语法：`asm("template", "constraints"[, arg1, arg2, ...]);`。

### 9.4 C FFI

- **外部声明**：`extern "C" func name(params...) -> RetType;`
  - 支持可变参数：`extern "C" func snprintf(buf: rawptr<byte>, n: usize, fmt: string, ...) -> int;`
  - 支持链接符号别名：`@link_name("c_symbol") extern "C" func vl_name(...) -> ...;`
  - `string` 传给 C 时自动传递 `const char*`；C 可变参数自动执行默认提升（`f32 -> f64`、窄整数 -> `i32`）。
- **C 回调**：顶层 vLang 函数可直接作为函数指针参数传给 `extern "C"` 函数（如 `qsort`）。
- **导出给 C**：
  - `export "C" func name(...) -> ... { ... }` 以未修饰 C 符号名、外部链接方式导出。
  - 可配合 `@link_name("custom_sym")` 指定导出符号名，配合 `@section(".text.boot")` 指定目标段名。

### 9.5 C 头文件绑定生成（`vlangc bindgen`）

```bash
vlangc bindgen path/to/header.h -o bindings.vl
```

自动提取 `#define` 整型常量、`enum`/`typedef enum`、`struct`/`typedef struct`（含 `@packed` 与定长数组字段）以及 `extern "C"` 函数原型。

### 9.6 Freestanding、无堆分配与自定义分配器

- `--freestanding`：仅链接 `libvlangrt-core.a`（无 libc、无线程、无环回收器）；禁止导入 `os`/`net` 与使用 `spawn`/`channel`/`select`；允许无 `main` 函数以生成目标文件。
- `--no-alloc`：编译期禁止一切隐式堆分配（`new`、堆容器构造与隐式初始化、`vector` 字面量、`f"..."` 格式化字符串、字符串 `+` 拼接）。
- 自定义分配器：宿主/内核代码在首次受管分配前通过 C ABI 接口 `vlang_set_allocator(const VlangAllocator*)` 注入自定义分配器（如固定池或 bump/arena 分配器）。

---

## 10. 编译器驱动（`vlangc`）速查

```bash
vlangc [run | bindgen] <source.vl | header.h> [options] [-- run-args...]
```

| 选项 | 说明 |
| --- | --- |
| `--check` / `-fsyntax-only` | 仅执行词法/语法/语义检查 |
| `run` / `--run` | 编译到临时文件并立即运行，结束后自动清理 |
| `bindgen <h> [-o out.vl]` | 从 C 头文件生成 vLang FFI 绑定 |
| `-c` / `-S` | 输出目标文件（`.o`）/ 目标汇编（`.s`） |
| `-emit-ir` / `-emit-bc` | 输出 LLVM IR（`.ll`）/ Bitcode（`.bc`） |
| `-emit-ast` / `-emit-scope` | 输出 AST / 作用域信息 |
| `-O0`..`-O3` / `-Os` / `-g` | 优化级别 / 调试信息 |
| `--target <triple>` | 指定交叉编译目标平台（如 `riscv64-unknown-linux-musl`） |
| `--freestanding` / `--no-alloc` | 独立无宿主模式 / 编译期禁止堆分配 |
| `-I <dir>` / `-D <k>[=<v>]` | 模块搜索路径 / 条件编译宏定义 |
| `-L <dir>` / `-l <lib>` / `-Wl,<arg>` | 链接器路径、库与透传参数 |
| `-static` / `-shared` | 静态链接 / 生成共享库 |
| `-Werror` / `-w` / `-ferror-limit=<N>` | 警告升级为错误 / 抑制警告 / 错误数量上限（默认 20） |
| `--color=auto\|always\|never` | 诊断输出颜色控制 |
| `-v` / `--verbose` / `-V` / `--version` | 输出后端命令与耗时 / 显示版本与默认目标 |

---

## 11. 附录：核心语法摘要（EBNF）

以下为当前语法的核心骨架摘要（精确产生式以 [src/parser.y](../src/parser.y) 为准）：

```ebnf
program         = { top_level_item } ;
top_level_item  = import_stmt
                | "pub" top_level_item
                | top_const_decl
                | enum_decl
                | class_decl | struct_decl | union_decl | interface_decl
                | extern_func_decl
                | func_decl
                | top_level_at_if ;

import_stmt     = "import" dotted_name [ "as" IDENT ] ";" ;
top_const_decl  = "const" IDENT [ ":" type ] "=" expr ";" ;

func_decl       = { "@section" "(" STRING ")" | "@link_name" "(" STRING ")" }
                  [ "export" STRING ]
                  "func" IDENT [ type_params ] "(" [ params ] ")" [ "->" return_type ] block ;

extern_func_decl = [ "@link_name" "(" STRING ")" ]
                   "extern" STRING "func" IDENT "(" [ params [ "," "..." ] ] ")" [ "->" return_type ] ";" ;

class_decl      = "class" IDENT [ type_params ] [ "extends" type ] [ "implements" type_list ] "{" { member } "}" ;
struct_decl     = { "@packed" | "@align" "(" INT ")" }
                  ( "struct" | "union" ) IDENT [ type_params ] [ "implements" type_list ] "{" { member } "}" ;
interface_decl  = "interface" IDENT "{" { "func" IDENT "(" [ params ] ")" [ "->" return_type ] ";" } "}" ;
enum_decl       = "enum" IDENT [ ":" int_type ] "{" enum_item { "," enum_item } [ "," ] "}" ;

type_params     = "<" type_param { "," type_param } ">" ;
type_param      = IDENT [ ":" IDENT ] ;

stmt            = var_decl | assign_stmt | expr_stmt
                | if_stmt | while_stmt | for_stmt | for_in_stmt
                | match_stmt | select_stmt | spawn_stmt | unsafe_stmt | asm_stmt
                | defer_stmt | return_stmt | "break" ";" | "continue" ";" | block ;
```
