# 4. 语句

## 4.1 语句与分号

简单语句以分号结尾，包括块中的最后一条：声明、赋值、表达式语句、`return`、`break`、`continue`、`defer x;`。带花括号的语句（`if`、`while`、`for`、`match`、`select`、`spawn`、`unsafe`、`defer { }`、`@if`）不需要分号。

表达式语句只能是有作用的表达式：函数或方法调用、`try`、`new`、`invoke`。单独写 `x + 1;` 是错误。单独的一对花括号 `{ ... }` 不是语句；需要新作用域时用 `if (true) { ... }` 或把代码提成函数。

## 4.2 变量声明

```vlang ignore
let x = 42;              // 由初值推导类型
let y: i64 = 100;        // 显式类型
let z: string;           // 零值
let a, b = pair();       // 解构多个返回值
let _, err = f();        // _ 丢弃不需要的值
const N = 16;            // 编译期常量
readonly start = now();  // 运行期只读
```

- 局部变量在声明处之后可见，到所在块结束为止。
- 内层块可以声明与外层同名的变量，遮住外层的变量；同一个块里不能重复声明。函数的参数和函数体属于同一个作用域。
- 解构时至少要有一个新名字；已经声明过的同名变量会被直接赋值，类型必须一致。
- 文件顶层只能声明 `const` 常量，没有全局变量。需要全局状态时，把它放进对象里传递，或使用 `once` 等同步类型。

```vlang
func pair() -> (int, string) { return 7, "seven"; }

func main() {
    let n, name = pair();
    let _, again = pair();
    let x = 1;
    if (n > 0) {
        let x = "shadow";
        println(x);
    }
    x, name = pair();
    println(n, name, again, x);
}
```
```text
shadow
7 seven seven 7
```

## 4.3 赋值

```vlang ignore
x = expr;
a, b = b, a;             // 先求出右侧所有的值，再依次写入左侧
v[i] += 1;               // 复合赋值：+= -= *= /= %= &= |= ^= <<= >>=
```

赋值的左侧可以是变量、字段、元素或 `_`。赋值是语句，不能出现在表达式里。

## 4.4 `if` 与 `while`

条件必须写在圆括号里，分支必须写在花括号里。`else if` 可以连写。

```vlang
func classify(n: int) -> string {
    if (n < 0) {
        return "negative";
    } else if (n == 0) {
        return "zero";
    } else {
        return "positive";
    }
}

func main() {
    let i = 3;
    while (i > 0) {
        print(classify(i - 2));
        if (i > 1) { print(", "); }
        i -= 1;
    }
    println();
}
```
```text
positive, zero, negative
```

## 4.5 `for`

C 风格的 `for` 三部分都必须写：初始化是一个声明或赋值，步进是一个赋值。

```vlang ignore
for (let i = 0; i < n; i += 1) { ... }
```

`for 变量 in 表达式` 遍历一个序列，变量名前后不加括号：

| 被遍历的值 | 得到的元素 |
|---|---|
| `vector<T>`、`deque<T>`、一维数组 `[N]T`、`span<T>` | 每个元素（副本） |
| `map<K, V>` | 每个键，顺序不确定 |
| `string` | 每个字节 |
| `channel<T>` | 每个收到的值，直到通道关闭且取空 |

`queue<T>` 不能遍历，用 `while (!q.empty()) { let x = q.pop(); ... }`。vLang 没有区间语法，数字循环请用 C 风格的 `for`。

```vlang
func main() {
    let total = 0;
    for (let i = 1; i <= 4; i += 1) { total += i; }
    let words = ["go", "on"];
    let letters = 0;
    for w in words {
        for b in w { letters += 1; }
    }
    let ages: map<string, int>;
    ages["x"] = 1;
    for k in ages { println(k, ages[k]); }
    println(total, letters);
}
```
```text
x 1
10 4
```

## 4.6 `break` 与 `continue`

`break;` 结束最内层的循环，`continue;` 进入它的下一轮。没有带标签的形式，要跳出多层循环时把循环提成函数并 `return`。`break` 和 `continue` 不能跨过函数、闭包或 `spawn` 的边界。

## 4.7 `match`

`match` 根据一个值选择分支。被匹配的值可以是整数、字符串、无负载枚举或带负载的枚举，不需要括号：

```vlang ignore
match 值 {
    case 模式1, 模式2 { ... }
    case 模式3 { ... }
    default { ... }
}
```

- 整数和字符串的模式是常量（字面量或 `const`），这时必须有 `default` 分支。
- 枚举的模式是成员名，可以写 `Color.Red` 或 `Red`。分支必须覆盖所有成员，否则要有 `default`。
- 带负载的变体用 `case Ok(v)` 解构，括号里的名字个数必须与负载字段一致，`_` 表示不需要的字段；这时变体名**不能**加枚举名前缀。
- 一个分支列出多个模式时，不能绑定负载（只能用 `_`）。
- 不支持区间、守卫条件和贯穿；每个分支执行完就结束 `match`。

```vlang
enum Shape {
    Circle(r: f64),
    Rect(w: f64, h: f64),
    Empty
}

func area(s: Shape) -> f64 {
    match s {
        case Circle(r) { return 3.0 * r * r; }
        case Rect(w, h) { return w * h; }
        case Empty { return 0.0; }
    }
    return 0.0;
}

func name(code: int) -> string {
    match code {
        case 200, 204 { return "ok"; }
        case 404 { return "not found"; }
        default { return "other"; }
    }
    return "";
}

func main() {
    println(area(Shape.Circle(r: 2.0)), area(Shape.Rect(w: 2.0, h: 3.0)), area(Shape.Empty));
    println(name(204), name(404), name(500));
}
```
```text
12.000000 6.000000 0.000000
ok not found other
```

## 4.8 `defer`

`defer 语句;` 或 `defer { ... }` 把代码推迟到**当前块**结束时执行。同一个块里的多个 `defer` 按相反的顺序执行。无论是正常走到块尾，还是通过 `return`、`break`、`continue` 或 `try` 离开，推迟的代码都会执行；`return` 的值在执行 `defer` 之前就已经求出。`defer` 里不能使用 `return` 和 `try`。`os.exit` 立即结束进程，不执行 `defer`。

```vlang
func work() -> int {
    let n = 1;
    defer println("first registered, runs last");
    defer { println("second registered, runs first"); }
    for (let i = 0; i < 2; i += 1) {
        defer println("end of iteration", i);
        n *= 10;
    }
    return n;
}

func main() { println("result", work()); }
```
```text
end of iteration 0
end of iteration 1
second registered, runs first
first registered, runs last
result 100
```

## 4.9 条件编译 `@if`

`@if (条件) { ... }` 在编译期选择代码，没有选中的分支不做语义检查（但必须能通过语法分析）。它可以写在文件顶层，也可以写在函数里。后续分支写作 `else @if (...) { ... }` 或 `else { ... }`。

条件可以使用 `!`、`&&`、`||`，以及字符串比较 `==`、`!=`。可用的标志：

| 标志 | 值 |
|---|---|
| `os` | `"vos"`、`"macos"`、`"linux"`、`"windows"`、`"unknown"` |
| `arch` | `"riscv64"`、`"aarch64"`、`"x86_64"`、`"unknown"` |
| `endian` | `"little"` |
| `target` | 完整的目标三元组 |
| `debug` | 是否使用了 `-g` |
| `freestanding`、`no_alloc` | 是否使用了 `--freestanding`、`--no-alloc` |
| 自定义 | 命令行 `-D NAME` 或 `-D NAME=VALUE` |

```vlang
@if (os == "vos") {
    func platform() -> string { return "vOS"; }
} else @if (os == "linux" || os == "macos") {
    func platform() -> string { return "unix"; }
} else {
    func platform() -> string { return "other"; }
}

func main() {
    @if (debug) {
        println("debug build");
    }
    println(platform() != "");
}
```
```text
true
```
