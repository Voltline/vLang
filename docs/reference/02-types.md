# 2. 类型

vLang 的类型分为两类：

- **值类型**：赋值和传参时复制整个值。标量、`simd<T, N>`、`struct`、`union`、定长数组和无负载的 `enum` 属于这一类。
- **引用类型**：赋值和传参时复制引用，多个变量指向同一个对象，由引用计数管理生命周期。`class` 对象、`string`、容器、通道、同步类型和函数值属于这一类。

带负载的 `enum` 和 `span` 也按值传递，但其中可以含有引用。内存管理的细节见 [8. 内存模型](08-memory.md)。

## 2.1 标量类型

| 类型 | 说明 |
|---|---|
| `i8` `i16` `i32` `i64` | 有符号整数 |
| `u8` `u16` `u32` `u64` | 无符号整数 |
| `int` | `i32` 的别名，整数字面量的默认类型 |
| `byte` | `u8` 的别名，字节字面量和字符串下标的类型 |
| `isize` `usize` | 与指针同宽的整数（64 位平台上为 64 位） |
| `f32` `f64` | IEEE-754 单精度、双精度浮点数 |
| `float` | `f32` 的别名，浮点字面量的默认类型 |
| `bool` | `true` 或 `false` |
| `void` | 只用作函数的返回类型，表示没有返回值 |

未初始化的变量是零值：数字为 0，`bool` 为 `false`，引用为 `nil`，容器为空容器，`struct` 和数组的每个成员都是零值。`let x;` 不写类型和初值时是值为 0 的 `int`。

## 2.2 数值转换

数值类型之间**可以隐式转换**，包括变窄的转换：赋值、传参、返回时值会被转换成目标类型。浮点数转整数向零截断，整数变窄时保留低位，变宽时按源类型做符号扩展或零扩展，转 `bool` 时非零为 `true`。

需要明确写出转换时使用类型名加括号：`i64(x)`、`u8(v)`、`f64(n)`、`bool(flags)`。规则与隐式转换相同。

无负载的枚举可以隐式转换为整数；整数转枚举必须写 `Color(n)`，值不是该枚举的成员时运行期 panic。字符串、容器、数组和引用类型之间没有隐式转换。

```vlang
func half(x: f64) -> f64 { return x / 2.0; }

func main() {
    let small: u8 = 300;
    let wide: i64 = -5;
    let narrow: i8 = wide;
    let n: int = 7.9;
    println(small, narrow, n, half(3), u16(-1), bool(0));
}
```
```text
44 -5 7 1.500000 65535 false
```

## 2.3 `const` 与 `readonly`

- `const` 定义**编译期常量**，初值必须能在编译期求出（字面量、其他常量以及它们的运算）。常量不占用运行期存储，可以写在文件顶层或函数里。字符串常量只能用字符串初始化，数值常量只能用数值初始化。
- `readonly` 定义**运行期只读**的变量：初值可以是任意表达式，之后不能再赋值。

两者都可以写成独立的声明（`const N = 4;`、`readonly x = f();`），也可以写在类型上（`let n: const int = 4;`、`let x: readonly int = f();`）。

**只读的深度。** 值类型的 `const`/`readonly` 变量整体不可修改，包括它的字段和元素。引用类型的 `readonly` 只表示变量不能再指向别的对象，对象本身仍然可以修改。要让对象的字段不可修改，在字段上写 `readonly`（见 [6.1 类](06-user-types.md#61-类-class)）。

`readonly` 也用于参数（函数里不能给它赋值）、字段（只能在构造时赋值）和视图 `span<readonly T>`（不能通过它修改元素）。

```vlang
const LIMIT = 100;
const GREETING: string = "hi";

func main() {
    const twice = LIMIT * 2;
    readonly start = twice + 1;
    let v: vector<int>;
    readonly items = v;
    items.push(start);      // 允许：items 不能改指别的 vector，但 vector 本身可以修改
    println(GREETING, twice, start, v.len());
}
```
```text
hi 200 201 1
```

```vlang error
struct P { let x: int; }

func main() {
    readonly p = P(x: 1);
    p.x = 2;
}
```
```text
不能修改只读变量 p 的成员或元素
```

数组长度、通道容量和 `@align` 的参数必须直接写数字字面量，不能使用 `const` 常量。

## 2.4 字符串 `string`

`string` 是不可变的字节序列，通常存放 UTF-8 文本。它是引用类型，复制字符串只增加引用计数。字符串的长度和下标都以字节为单位；`s[i]` 的类型是 `byte`，越界时 panic。

字符串支持 `+` 连接，`==` `!=` `<` `<=` `>` `>=` 按字节比较，`for b in s` 逐字节遍历。方法表见 [11.4 内置类型的方法](11-stdlib.md#114-内置类型的方法)。字符串只能和字符串相加，把数字变成文字请用 f 字符串。

```vlang
func main() {
    let s = "héllo";
    let count = 0;
    for b in s { if (b >= 128) { count += 1; } }
    println(s.len(), count, s[0], "abc" < "abd", "x" + "y");
}
```
```text
6 2 104 true xy
```

## 2.5 视图 `span<T>`

`span<T>` 借用一段连续的元素，不复制数据。它来自 `vector`、定长数组、字符串（`s.bytes()` 得到 `span<readonly byte>`）、`sys.Mapping` 或 `unsafe` 中的裸指针。`span<readonly T>` 只能读不能写；`span<T>` 可以隐式转换为 `span<readonly T>`，反之不行。

视图不拥有元素，所以编译器限制它的用法，防止它比被借用的数据活得久：

- 只能作为局部变量、参数和返回值，不能作为字段、容器元素或数组元素；
- 不能被闭包或 `spawn` 捕获；
- 不能返回指向本函数局部数组的视图；
- 不能把内层作用域里数组的视图赋给外层作用域的变量。

对函数调用的结果，编译器假定它可能指向任何作为实参传入的视图所借用的数据。

```vlang
func sum(xs: span<readonly int>) -> int {
    let total = 0;
    for x in xs { total += x; }
    return total;
}

func main() {
    let v: vector<int> = [1, 2, 3, 4];
    let a: [3]int = [10, 20, 30];
    let tail = v.span(2, 2);
    tail[0] = 7;
    println(sum(v.span()), sum(a.span()), sum(tail), v[2]);
}
```
```text
14 60 11 7
```

```vlang error
func first() -> span<int> {
    let a: [4]int;
    return a.span();
}

func main() {}
```

## 2.6 定长数组 `[N]T`

`[N]T` 是 N 个 T 连续存放的值类型，N 必须是整数字面量。赋值和传参复制整个数组。下标越界时 panic。数组可以用列表字面量初始化，也可以不初始化（所有元素为零值）。

多维数组有两种写法：`[M][N]T` 是“数组的数组”，用 `a[i][j]` 访问；`[M, N]T` 是一个按行存放的二维数组，用 `a[i, j]` 访问。列表字面量和 `for ... in` 只用于一维数组。

```vlang
func main() {
    let a: [4]int = [1, 2, 3, 4];
    let b = a;
    b[0] = 100;
    let grid: [2][3]int;
    grid[1][2] = 5;
    let m: [2, 3]int;
    m[1, 2] = 6;
    println(a[0], b[0], a.len(), grid[1][2], m[1, 2], sizeof([2, 3]int));
}
```
```text
1 100 4 5 6 24
```

## 2.7 容器与其他内置类型

| 类型 | 说明 |
|---|---|
| `vector<T>` | 可增长的数组；`[a, b, c]` 是 `vector` 字面量 |
| `map<K, V>` | 哈希表，键可以是整数、字符串等可比较的类型 |
| `deque<T>`、`queue<T>` | 双端队列、先进先出队列 |
| `channel<T>`、`channel<T, N>` | 通道，见 [9.3 通道](09-concurrency.md#93-通道) |
| `atomic<T>`、`mutex`、`mutex<T>`、`rwlock`、`rwlock<T>`、`condvar`、`once`、`cancel_token` | 同步类型，见 [9. 并发](09-concurrency.md) |
| `weak T` | 弱引用，见 [8.3 弱引用](08-memory.md#83-弱引用) |
| `rawptr<T>` | 裸指针，见 [10.2 裸指针](10-unsafe-ffi.md#102-裸指针-rawptrt) |
| `error` | 内置的错误类，见 [5.3 error 与 try](05-functions.md#53-error-与-try) |

容器都是引用类型，声明时就是一个空容器，不需要 `new`。也可以用构造写法：`vector<int>(n)`、`vector<int>(n, fill)`、`map<string, int>()`。

```vlang
func fill(v: vector<int>) { v.push(42); }

func main() {
    let v: vector<int>;
    fill(v);
    let w = v;
    w.push(7);
    let names = ["a", "b"];
    let zeros = vector<f64>(3);
    println(v.len(), v[0], names.len(), zeros.len());
}
```
```text
2 42 2 3
```

## 2.8 函数类型与多返回值

`func(A, B) -> R` 是接受 A、B 并返回 R 的函数值的类型；没有返回值时写 `func(A)` 或 `func(A) -> void`。函数值可以存进变量、字段和容器，也可以作为参数传递，见 [5.4 函数值与闭包](05-functions.md#54-函数值与闭包)。和 C 交互时的函数指针是另一个类型 `extern "C" func(A, B) -> R`，见 [10.4](10-unsafe-ffi.md#104-调用-c-函数)。

函数可以返回多个值，返回类型写作 `-> (A, B)`。多个返回值只能在调用处解构（`let a, b = f();`），不能作为一个整体存放或参与运算。vLang 没有独立的元组类型。

## 2.9 向量 `simd<T, N>`

`simd<T, N>` 是 N 个 T 组成的定长向量，按值存放，一条指令同时处理所有通道。T 是整数、浮点数或 `bool`，N 是 2、4、8、16、32 或 64，必须直接写数字。它编译为 LLVM 的向量类型，在 AArch64 上是 NEON，在 x86-64 上是 SSE/AVX；目标没有向量指令时（例如不带 V 扩展的 RISC-V）逐个通道计算，结果相同。

| 写法 | 说明 |
|---|---|
| `simd<f32, 4>(a, b, c, d)` | 逐个给出每个通道，个数必须等于 N |
| `simd<f32, 4>.splat(x)` | 每个通道都是 x |
| `simd<f32, 4>.load(s, i)` | 从 `span<f32>`、`span<readonly f32>` 或 `vector<f32>` 的第 i 个元素起读 N 个 |
| `v.store(s, i)` | 写到可写的 span 或 vector 的 `[i, i + N)`；读写越界时 panic |
| `simd<f32, 4>.from(v)` | 逐通道转换类型，通道数相同；浮点转整数超出范围时取最近的值，NaN 为 0 |
| `v[i]`、`v.with(i, x)` | 读一个通道；得到第 i 个通道换成 x 的新值（通道不能单独赋值） |

运算符 `+ - * / % & | ^ << >>` 和一元 `- ~` 按通道进行，规则与标量相同（整数回绕，除以零 panic，移位量按位宽取模）。浮点只有 `+ - * /`。另一侧可以是一个标量，它会铺满每个通道；整数向量不能和浮点数运算，先用 `.from()` 转换。

比较 `== != < <= > >=` 得到掩码 `simd<bool, N>`。掩码用 `& | ^ ~` 组合，`m.any()`、`m.all()` 得到一个 `bool`，`m.select(a, b)` 逐通道在 a、b 中选。掩码不能直接作为 `if` 或 `while` 的条件。

| 方法 | 适用 | 结果 |
|---|---|---|
| `sum()`、`reduce_min()`、`reduce_max()` | 数值 | 所有通道合成一个 T（浮点的 `sum` 按树形相加） |
| `min(o)`、`max(o)`、`abs()` | 数值 | 逐通道 |
| `sqrt()`、`floor()`、`ceil()`、`round()`、`fma(b, c)` | 浮点 | 逐通道；`fma` 为 `this * b + c`，只舍入一次 |
| `any()`、`all()`、`select(a, b)` | 掩码 | 见上 |

```vlang
func main() {
    let src: vector<f32> = [1.0, 4.0, 9.0, 16.0, 25.0, 36.0, 49.0, 64.0];
    let out = vector<f32>(8, 0.0);
    for (let i = 0; i < src.len(); i += 4) {
        let v = simd<f32, 4>.load(src, i);
        let big = v > 10.0;
        big.select(v.sqrt(), v * 2.0).store(out.span(), i);
    }
    println(out[0], out[3], out[7]);
    let n = simd<i32, 4>(7, -8, 9, -10);
    println(n.abs().sum(), (n >> 1)[1], simd<f32, 4>.from(n).reduce_max());
}
```
```text
2.000000 4.000000 8.000000
34 -4 9.000000
```

`simd` 不能直接打印，打印它的通道。它可以作为字段、数组和容器的元素，也可以在线程间共享。

### 2.9.1 按 CPU 扩展编译：`@target_feature` 与 `cpu.has`

`@target_feature("...")` 写在函数前面，只让这个函数按给出的 CPU 扩展编译，其余代码不变。函数里的 `simd<T, N>` 会用上这些扩展的向量指令，例如不带 V 扩展的 RISC-V 上原来逐个通道计算的循环，标上 `"v"` 后就是 RVV 指令。

| 目标 | 扩展名 |
|---|---|
| riscv64 | `"v"` |
| aarch64 | `"neon"`（总是有）、`"sve"`、`"sve2"`（包含 `sve`）、`"dotprod"` |
| x86_64 | `"avx2"`、`"fma"`、`"avx512f"`（包含 `avx2` 和 `fma`） |

写另一个架构的扩展名是编译错误，需要放进 `@if (arch == "...")`。

CPU 没有这个扩展时执行这样的函数会因非法指令退出，所以调用它只能在三种地方：

- 标了同样（或更多）扩展的函数里；
- `if (cpu.has("v")) { ... }` 的 then 分支里，条件可以用 `&&` 连接几个 `cpu.has`；
- `unsafe` 块里。

`import cpu;` 之后：`cpu.has("v")` 运行时判断 CPU 有没有这个扩展，参数必须直接写扩展名；`cpu.vector_bytes()` 返回向量寄存器的字节数（RISC-V 的 `vlenb`，SVE 的向量长度，NEON 为 16，没有向量单元时为 0）。

```vlang ignore
import cpu;

@target_feature("v")
func sum8_v(s: span<readonly f32>) -> f32 { return simd<f32, 8>.load(s, 0).sum(); }

func sum8(s: span<readonly f32>) -> f32 {
    if (cpu.has("v")) { return sum8_v(s); }
    return simd<f32, 8>.load(s, 0).sum();   // 没有 V 扩展：逐个通道计算
}
```

#### 按 CPU 选一份：`@dispatch`

`@dispatch("...")` 写在顶层函数前面：同一个函数体按每个扩展各编译一份，再加一份不带扩展的；第一次调用时按写出的先后选 CPU 有的第一个（都没有时用不带扩展的那份），之后直接调用选定的那份。调用方不用写 `cpu.has`。

```vlang ignore
@dispatch("v")                  // riscv64
@dispatch("sve", "dotprod")     // aarch64
@dispatch("avx2")               // x86_64
func dot(x: span<readonly i32>, y: span<readonly i32>) -> i64 {
    let s: i64 = 0;
    for (i, m) in simd<i32, 8>.steps(x.len()) {
        s += (simd<i32, 8>.load(x, i, m) * simd<i32, 8>.load(y, i, m)).sum();
    }
    return s;
}
```

- 可以写几个 `@dispatch`，也可以写别的架构的扩展名：它们只在那个架构上生效，所以不必放进 `@if`。目标架构总有的扩展（AArch64 的 `"neon"`）就是不带扩展的那份。
- 函数体按不带扩展的规则检查（每一份都要能编译）：里面不能用可伸缩的 `simd<T>`，调用标了 `@target_feature` 的函数仍要 `cpu.has` 保护。定长的 `simd<T, N>` 和普通循环在每一份里按那个扩展的指令生成。
- 不能和 `@target_feature`、`export`、`@link_name` 一起用，也不能用于泛型函数。

### 2.9.2 可伸缩向量 `simd<T>`

不写通道数的 `simd<T>` 是可伸缩向量：一个向量寄存器（组）里能放几个 T 由 CPU 决定，运行时才知道。T 是 8、16、32 或 64 位的整数或浮点数。它对应 LLVM 的 `<vscale x k x T>`，k = 128 / T 的位宽：在 AArch64 SVE 上正好是一个 Z 寄存器，在 RISC-V V 上是 LMUL = 2 的寄存器组。

`simd<T>` 只能出现在标了可伸缩向量扩展（riscv64 的 `"v"`，aarch64 的 `"sve"` 或 `"sve2"`）的函数里，而且只能做局部变量、参数和返回值：不能做字段、数组或容器的元素，不能被匿名函数或 `spawn` 捕获，也不能用 `sizeof`。x86-64 没有可伸缩向量。

| 写法 | 说明 |
|---|---|
| `simd<T>.lanes()` | 通道数（`int`） |
| `simd<T>.active(i, n)` | 掩码：第 j 个通道为真当且仅当 `i + j < n`，用来处理循环的最后一段 |
| `simd<T>.load(s, i, m)`、`v.store(s, i, m)` | 只读写掩码为真的通道；为真的通道必须在 span/vector 的范围内，否则 panic。定长的 `simd<T, N>` 也可以这样用 |
| `m.count()` | 掩码里为真的通道数（`int`） |

其余的写法与 `simd<T, N>` 相同（`splat`、`load(s, i)`、`store(s, i)`、`from`、运算符、比较、`select`、归约和逐通道的方法），只是不能逐个给出通道。`v[i]` 和 `with` 的下标在运行时检查。掩码只能由比较或 `active` 得到，不能写成类型。

```vlang ignore
@target_feature("v")        // AArch64 上写 "sve"
func axpy(a: f32, x: span<readonly f32>, y: span<f32>) {
    let n = x.len();
    let i = 0;
    while (i < n) {
        let m = simd<f32>.active(i, n);
        let v = simd<f32>.load(x, i, m) * a + simd<f32>.load(y, i, m);
        v.store(y, i, m);
        i += m.count();
    }
}
```

这段代码在 128 位到 1024 位的向量上结果都一样，也没有单独处理末尾的循环。`test_cross.sh` 在 QEMU 里按几种向量宽度跑这些用例。

#### 按向量宽度遍历：`for (i, m) in simd<T>.steps(n)`

上面的 `while` 循环可以直接写成 `for`：`i` 从 0 开始，每一轮是这一轮的起点，`m` 是 `[i, n)` 里最多一个向量的通道；下一轮的 `i` 是 `i + m.count()`，走完 `[0, n)` 为止。`i` 和 `m` 都不能赋值，循环体里可以 `break` 和 `continue`。定长的 `simd<T, N>.steps(n)` 也可以这样用，每轮 N 个通道。`steps` 只能写在这种 `for` 的 `in` 后面。

```vlang ignore
@target_feature("v")        // AArch64 上写 "sve"
func axpy(a: f32, x: span<readonly f32>, y: span<f32>) {
    for (i, m) in simd<f32>.steps(x.len()) {
        let v = simd<f32>.load(x, i, m) * a + simd<f32>.load(y, i, m);
        v.store(y, i, m);
    }
}
```

在 RISC-V V 上，这种循环里的 `simd<T>` 用这一轮的 `vl` 读写（`vsetvli` 之后不带掩码的 `vle`/`vse`），不再用掩码寄存器；`load(s, i, m)` 得到的 vl 之后的通道仍为 0。在 SVE 上它是 `whilelo` 给出的谓词。

### 2.9.3 架构专用的指令：`arch.neon` 与 `arch.rvv`

`simd<T, N>` 和 `simd<T>` 表达不了的几种指令放在这两个内建模块里，参数和返回值都是 simd 类型。两个模块在任何架构上都可以导入，调用要写在对应架构的 `@if (arch == "...")` 里；需要扩展的函数和 `@target_feature` 函数一样，要 `cpu.has` 保护或在标了这个扩展的函数里调用。每个函数都会内联成一条（或几条）指令。

`import arch.neon;`（aarch64）

| 函数 | 指令 | 说明 |
|---|---|---|
| `neon.tbl(t: simd<u8, 16>, i: simd<u8, 16>) -> simd<u8, 16>` | `tbl` | 查表：第 j 个通道是 `t[i[j]]`，`i[j] >= 16` 时为 0 |
| `neon.tbl2(a, b, i)` | `tbl` | 两个表拼成 32 项 |
| `neon.sdot(acc: simd<i32, 4>, a: simd<i8, 16>, b: simd<i8, 16>) -> simd<i32, 4>` | `sdot` | 每 4 个 i8 乘积之和加到 acc 的一个通道；需要 `"dotprod"` |
| `neon.udot(acc: simd<u32, 4>, a: simd<u8, 16>, b: simd<u8, 16>)` | `udot` | 无符号版本；需要 `"dotprod"` |
| `neon.addp_f32(a, b: simd<f32, 4>)`、`neon.addp_i32(a, b: simd<i32, 4>)` | `faddp`、`addp` | 相邻两个通道相加：前一半来自 a，后一半来自 b |
| `neon.mull_u8(a, b: simd<u8, 8>) -> simd<u16, 8>`、`neon.mull_i16(a, b: simd<i16, 4>) -> simd<i32, 4>` | `umull`、`smull` | 乘法，结果位宽加倍 |
| `neon.qrdmulh_i16(a, b: simd<i16, 8>) -> simd<i16, 8>` | `sqrdmulh` | 定点 Q15 乘法，取整并饱和 |
| `neon.rbit(v: simd<u8, 16>)` | `rbit` | 每个字节按位倒序 |

`import arch.rvv;`（riscv64，可伸缩 `simd<T>`，在标了 `"v"` 的函数里用）；T 为 `u8`、`u16`、`u32`、`i32`、`f32`、`u64`、`f64`，下标和 T 同宽

| 函数 | 指令 | 说明 |
|---|---|---|
| `rvv.gather_T(v: simd<T>, idx: simd<uN>) -> simd<T>` | `vrgather.vv` | 第 j 个通道是 `v[idx[j]]`，越界时为 0 |
| `rvv.slide_down_T(v: simd<T>, n: int) -> simd<T>` | `vslidedown` | 第 j 个通道是 `v[j + n]`，越界时为 0 |
| `rvv.slide_up_T(low: simd<T>, v: simd<T>, n: int) -> simd<T>` | `vslideup` | 前 n 个通道取 low，其余是 `v[j - n]` |
| `rvv.compress_T(v: simd<T>, m, fill: simd<T>) -> simd<T>` | `vcompress.vm` | 把掩码为真的通道依次排到前面，其余通道取 fill |

SVE 的模块（`arch.sve`）还没有。

## 2.10 布局查询

`sizeof(T)`、`alignof(T)` 和 `offsetof(T, 字段)` 在编译期求值，可以用来初始化 `const` 常量。引用类型（对象、字符串、容器）按一个指针的大小计算。`struct` 的布局规则与 C 相同，见 [6.2 struct](06-user-types.md#62-struct) 和 [ABI v1](../abi.md)。

```vlang
struct Header {
    let tag: u8;
    let size: u32;
    let name: string;
}

const HEADER_SIZE = sizeof(Header);

func main() {
    println(HEADER_SIZE, alignof(Header), offsetof(Header, size), offsetof(Header, name));
}
```
```text
16 8 4 8
```
