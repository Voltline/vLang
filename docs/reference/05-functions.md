# 5. 函数与错误处理

## 5.1 函数

```vlang ignore
func 名字(参数1: 类型, 参数2: 类型) -> 返回类型 { ... }
func 名字(参数: 类型) { ... }            // 省略返回类型：没有返回值（void）
```

- 函数可以在文件顶层按任意顺序声明，也可以互相递归调用，不需要前向声明。
- 参数按值传递：值类型复制一份，引用类型复制引用（调用方和被调函数看到同一个对象）。函数里可以给参数赋值，这只改变函数自己的副本；写成 `x: readonly int` 则不允许赋值。
- 参数可以有默认值，调用时可以按名字给出，最后一个函数参数可以写成尾随闭包，见下面的[默认值、具名实参与尾随闭包](#默认值具名实参与尾随闭包)。没有可变参数（只用于 `extern "C"` 声明，见 [10.4](10-unsafe-ffi.md#104-调用-c-函数)）。
- 函数可以嵌套声明在任何块里，见 [5.4](#54-函数值与闭包)。
- 泛型函数见 [6.5 泛型](06-user-types.md#65-泛型)。

```vlang
func is_even(n: int) -> bool {
    if (n == 0) { return true; }
    return is_odd(n - 1);
}

func is_odd(n: int) -> bool {
    if (n == 0) { return false; }
    return is_even(n - 1);
}

func bump(n: int, v: vector<int>) {
    n += 1;
    v.push(n);
}

func main() {
    let n = 1;
    let v: vector<int>;
    bump(n, v);
    println(is_even(10), is_odd(7), n, v[0]);
}
```
```text
true true 1 2
```

### 默认值、具名实参与尾随闭包

参数写成 `名字: 类型 = 值` 就有了默认值，调用时可以省略。默认值必须是编译期常量：数字、字符串、`true` / `false`、`nil`，或 `const` 常量（不能是枚举值或函数调用）；它在每个调用处按字面量代入，所以别的模块调用时看到的也是同一个值。有默认值的参数要放在后面，只有最后一个函数参数可以跟在它们之后（它由尾随闭包给出）。

调用时，位置实参在前，具名实参 `名字: 值` 在后，具名实参按参数的声明顺序书写，任何参数都可以具名给出。全部具名的 `f(width: 1)` 与 struct 的具名构造写法相同：名字是函数或方法时就是调用。

最后一个参数是函数时，可以把闭包写在括号之后：`f(a) func(x: int) { ... }` 与 `f(a, func(x: int) { ... })` 相同。

构造函数按参数个数重载，不能有默认值；接口方法、外部函数和匿名函数也不能有。函数值（`func(int)` 类型）只能按位置调用。

```vlang
const GAP = 8;

func label(text: string, size: int = 13, bold: bool = false) -> string {
    return f"{text}/{size}/{bold}";
}

func row(spacing: int = GAP, each: func(int) -> string) -> string {
    let out = "";
    for (let i = 0; i < 3; i += 1) { out += each(i * spacing); }
    return out;
}

func main() {
    println(label("a"));
    println(label("b", 20));
    println(label("c", bold: true));
    println(label(text: "d", size: 9));
    println(row() func(x: int) -> string { return f"[{x}]"; });
    println(row(spacing: 1) func(x: int) -> string { return f"{x}"; });
}
```
```text
a/13/false
b/20/false
c/13/true
d/9/false
[0][8][16]
012
```

## 5.2 返回值

`return 表达式;` 返回一个值，`return a, b;` 返回多个值，`return;` 用于没有返回值的函数。返回类型 `-> (A, B)` 表示返回两个值，调用方必须解构：

```vlang ignore
let q, r = divmod(7, 2);
let _, r2 = divmod(9, 4);
```

多个返回值不能整体存进一个变量，也不能直接参与运算或作为一个实参传递。

省略返回类型的函数没有返回值，在其中 `return 1;` 是编译错误。

有返回值的函数不能执行到末尾：编译器检查每条路径都以 `return` 结束，否则报错。这些语句算作“不会执行到后面”：`return`、`os.exit(...)`、两个分支都不会执行到后面的 `if`/`else`、每个分支都不会执行到后面的 `match` 和 `select`，以及不含 `break` 的 `while (true)`。检查不分析条件的值，所以 `if (x > 0) { return 1; } if (x <= 0) { return 0; }` 仍然要在最后补一个 `return`。

```vlang
enum Dir { Up, Down }

func step(d: Dir) -> int {
    match d {
        case Up { return 1; }
        case Down { return -1; }
    }
}

func first_power_above(limit: int) -> int {
    let n = 1;
    while (true) {
        if (n > limit) { return n; }
        n *= 2;
    }
}

func main() { println(step(Dir.Down), first_power_above(100)); }
```
```text
-1 128
```

```vlang error
func sign(x: int) -> int {
    if (x > 0) { return 1; }
    if (x < 0) { return -1; }
}

func main() {}
```
```text
可能执行到末尾而没有 return
```

## 5.3 error 与 try

可能失败的函数把 `error` 作为最后一个返回值：成功时返回 `nil`，失败时返回描述问题的 `error` 对象。`error` 是内置的类：

```vlang ignore
class error {
    let text: readonly string;
    error(text: string);
    func message() -> string;
    func kind() -> int;      // 默认返回 0，子类可以覆盖，用来区分错误种类
}
```

`error("...")` 创建一个错误（可以不写 `new`）。打印一个 `error` 时输出它的消息，`nil` 输出 `nil`。需要更多信息时继承 `error`，例如 `os.Error` 用 `kind()` 返回 `os.Kind` 的成员。

`try 表达式` 处理调用的结果：如果最后一个返回值是非 `nil` 的 `error`，当前函数立即返回——其他返回值为零值，`error` 原样传给调用方；否则 `try` 的值是去掉 `error` 之后剩下的返回值。

- `try` 只能用在最后一个返回值为 `error` 的函数里；
- 被调函数只返回 `error` 时，`try f();` 单独作为一条语句；
- `try` 不能出现在 `defer` 里。

调用返回 `error` 的函数却完全忽略结果时，编译器会给出警告。

```vlang
class ParseError extends error {
    let line: readonly int;
    ParseError(text: string, line: int) {
        super(text);
        this.line = line;
    }
    override func kind() -> int { return 1; }
}

func check(line: string, n: int) -> error {
    if (line == "") { return new ParseError("empty line", n); }
    return nil;
}

func total(lines: vector<string>) -> (i64, error) {
    let sum: i64 = 0;
    for (let i = 0; i < lines.len(); i += 1) {
        try check(lines[i], i + 1);
        sum += try parse_int(lines[i]);
    }
    return sum, nil;
}

func main() {
    let a, err = total(["1", "2", "39"]);
    println(a, err);
    let b, err2 = total(["1", "x"]);
    println(b, err2);
    let c, err3 = total(["1", ""]);
    println(c, err3, err3.kind());
}
```
```text
42 nil
0 invalid integer: x
0 empty line 1
```

## 5.4 函数值与闭包

函数是值，类型写作 `func(A, B) -> R`。顶层函数的名字可以直接当作函数值使用。

**匿名函数**写作 `func(参数) -> 返回类型 { ... }`。它**按值捕获**用到的外层变量：创建时复制一份，之后外层变量的变化与它无关；闭包对捕获副本的修改在多次调用之间保留。被捕获的引用类型仍然指向同一个对象。

**具名的嵌套函数**（在块里用 `func 名字(...) { ... }` 声明）**按引用捕获**外层变量，可以读写它们；因此用到外层变量的嵌套函数不能作为值离开声明它的函数。

内置函数（如 `println`）和 `extern "C"` 函数不能直接当作函数值，需要包一层匿名函数。

```vlang
func make_counter(start: int) -> func() -> int {
    let n = start;
    return func() -> int {
        n += 1;
        return n;
    };
}

func apply(f: func(int) -> int, x: int) -> int { return f(x); }

func double(x: int) -> int { return x * 2; }

func main() {
    let next = make_counter(10);
    next();
    println(next(), next());

    let base = 100;
    let add_base = func(x: int) -> int { return x + base; };
    base = 0;
    println(apply(add_base, 1), apply(double, 21));

    let hits = 0;
    func record() { hits += 1; }
    record();
    record();
    println(hits);
}
```
```text
12 13
101 42
2
```

## 5.5 程序入口

程序从 `func main()` 开始执行，它没有参数，返回 `void` 或 `int`。返回 `int` 时这个值就是进程的退出码；返回 `void` 时退出码为 0。命令行参数用 `os.args()` 取得，提前退出用 `os.exit(code)`。被导入的模块里不能有 `main`。用 `--freestanding` 编译目标文件或内核模块时可以没有 `main`。
