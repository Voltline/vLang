# 6. 自定义类型

| | `class` | `struct` | `union` | `enum` |
|---|---|---|---|---|
| 语义 | 引用（堆上，引用计数） | 值 | 值 | 值 |
| 创建 | `new C(...)` | `S(字段: 值, ...)` | `U(某个字段: 值)` | `E.成员`、`E.变体(字段: 值)` |
| 继承 | 单继承 `extends` | 无 | 无 | 无 |
| 方法 | 有，可以重写 | 有 | 无 | 无 |
| 实现接口 | 可以，也可以作为接口值 | 可以，只用于泛型约束 | 不可以 | 不可以 |
| 泛型 | 可以 | 可以 | 不可以 | 不可以 |

## 6.1 类 `class`

```vlang ignore
class 名字 extends 父类 implements 接口1, 接口2 {
    let 字段: 类型;
    let 只读字段: readonly 类型;
    名字(参数...) { ... }            // 构造函数，与类同名，可以没有
    ~名字() { ... }                  // 析构函数，可以没有
    func 方法(参数...) -> 类型 { ... }
    override func 父类方法(...) { ... }
}
```

- 对象用 `new 名字(实参)` 创建，存放在堆上，由引用计数管理。类类型的变量是引用，未初始化时为 `nil`；对 `nil` 访问成员会在运行期 panic 并报告位置。
- 方法里用 `this.字段` 访问字段，用 `this.方法()` 调用其他方法，`this` 不能省略。
- 字段在构造函数运行之前已经是零值。`readonly` 字段只能在本类的构造函数里通过 `this.字段 = ...` 赋值。
- 析构函数在最后一个强引用消失时运行（被环回收器回收时也会运行），从子类到父类依次执行。
- 类没有访问控制：可见的类，其字段和方法都可见。模块之间的可见性用 `pub` 控制，见 [7.2](07-modules.md#72-pub-与可见性)。

**继承。** `extends` 指定唯一的父类。重写父类方法必须写 `override`，签名必须完全一致。子类构造函数可以用 `super(...)` 调用父类构造函数，它必须是第一条语句；方法里用 `super.方法(...)` 调用父类的实现。方法调用总是按对象的实际类型分发。子类对象可以隐式转换为父类类型。

```vlang
class Animal {
    let name: readonly string;
    Animal(name: string) { this.name = name; }
    func sound() -> string { return "..."; }
    func describe() -> string { return this.name + " says " + this.sound(); }
}

class Dog extends Animal {
    let tricks: int;
    Dog(name: string) { super(name); }
    override func sound() -> string { return "woof"; }
    ~Dog() { println("bye", this.name); }
}

func main() {
    let pets: vector<Animal> = [new Animal("generic"), new Dog("rex")];
    for p in pets { println(p.describe()); }
    let d = new Dog("tmp");
    d.tricks += 1;
    println(d.tricks);
    d = nil;
    println("end");
}
```
```text
generic says ...
rex says woof
1
bye tmp
end
bye rex
```

## 6.2 struct

`struct` 是值类型：赋值、传参和放进容器时复制整个值，不需要 `new`。构造时必须写字段名，没写的字段为零值。字段的布局与 C 的 `struct` 相同（按声明顺序，按 C 的规则对齐），所以可以直接与 C 代码、设备和文件格式交换数据。

- `struct` 可以有方法（在方法里修改 `this.字段` 修改的是调用者的那个值）和 `readonly` 字段（只能在构造时给出）。
- 字段可以是字符串、对象等引用类型，编译器会生成正确的复制和销毁代码。
- `@packed` 去掉字段间的填充（对齐为 1），`@align(N)` 指定最小对齐（N 为 2 的幂）。`@packed` 的 `struct` 不能包含引用类型的字段。
- `struct` 不能直接或间接包含自己（但可以包含指向自己类型的 `class` 引用）。

```vlang
@align(16)
struct Vec3 {
    let x: f32;
    let y: f32;
    let z: f32;
    func dot(o: Vec3) -> f32 { return this.x * o.x + this.y * o.y + this.z * o.z; }
    func scale(k: f32) { this.x *= k; this.y *= k; this.z *= k; }
}

@packed
struct Header {
    let tag: u8;
    let size: u32;
}

func main() {
    let a = Vec3(x: 1.0, y: 2.0, z: 3.0);
    let b = a;
    b.scale(2.0);
    let up = Vec3(y: 1.0);
    println(a.x, b.x, a.dot(b), up.z);
    println(sizeof(Vec3), alignof(Vec3), sizeof(Header), offsetof(Header, size));
}
```
```text
1.000000 2.000000 28.000000 0.000000
16 16 5 1
```

## 6.3 union

`union` 的所有字段共享同一块内存，大小为最大的字段。构造时给出一个字段，读取其他字段得到同一块内存按另一种类型解释的结果。`union` 只能包含没有引用的值类型字段，可以使用 `@align(N)`，没有方法。

```vlang
union Bits {
    let f: f32;
    let u: u32;
}

func main() {
    let b = Bits(f: 1.0);
    println(f"{b.u:x}", sizeof(Bits));
}
```
```text
3f800000 4
```

## 6.4 枚举 `enum`

**无负载的枚举**是一组具名的整数常量。成员默认从 0 开始依次加 1，也可以写 `= 值`（字面量、对前面成员的运算）。`: 类型` 指定底层整数类型，默认为 `int`。成员必须带枚举名访问：`Color.Red`。

```vlang
enum Color : u8 {
    Red = 1,
    Green = 2,
    Blue = Red | Green,
    Black
}

func main() {
    let c = Color.Blue;
    let n: int = c;
    println(n, int(Color.Black), sizeof(Color), Color(2) == Color.Green);
}
```
```text
3 4 1 true
```

**带负载的枚举**的变体可以携带具名字段。构造时写 `枚举名.变体(字段: 值)`，没有负载的变体写 `枚举名.变体`。取出负载要用 `match`，见 [4.7 match](04-statements.md#47-match)。带负载的枚举是值类型，不能转换为整数，也不能直接或间接包含自己。

```vlang
enum Token {
    Number(value: i64),
    Word(text: string),
    End
}

func show(t: Token) -> string {
    match t {
        case Number(v) { return f"num {v}"; }
        case Word(w) { return "word " + w; }
        case End { return "end"; }
    }
    return "";
}

func main() {
    let tokens = [Token.Number(value: 42), Token.Word(text: "hi"), Token.End];
    for t in tokens { println(show(t)); }
}
```
```text
num 42
word hi
end
```

## 6.5 泛型

函数、`class` 和 `struct` 可以带类型参数。编译器为每组用到的类型参数生成一份专门的代码，运行时没有装箱和额外开销。

```vlang ignore
func max<T>(a: T, b: T) -> T { ... }
class Stack<T> { ... }
struct Pair<A, B> { ... }
func total<T: Shape>(xs: vector<T>) -> f64 { ... }   // T 必须实现 Shape
```

- 调用泛型函数时，类型参数通常可以从实参推导出来；推导不出来时显式写出：`max<f64>(2, 1.5)`、`new Stack<string>()`、`Pair<int, string>(first: 1, second: "a")`、`mod.make<int>()`。
- 每个类型参数最多一个约束 `T: 接口`。带约束时，泛型代码里可以调用接口的方法，实例化时编译器检查类型参数是否实现了该接口。
- 没有约束的类型参数只能做所有类型都支持的操作（赋值、传递、放进容器）；对它使用运算符时，在实例化时检查。
- 方法本身不能再带类型参数；枚举、`union` 和接口不能是泛型的；嵌套声明的函数不能是泛型的。

```vlang
class Stack<T> {
    let items: vector<T>;
    func push(x: T) { this.items.push(x); }
    func pop() -> T { return this.items.pop(); }
    func size() -> int { return this.items.len(); }
}

struct Pair<A, B> {
    let first: A;
    let second: B;
}

func larger<T>(a: T, b: T) -> T {
    if (a > b) { return a; }
    return b;
}

func main() {
    let s = new Stack<string>();
    s.push("a");
    s.push("b");
    let p = Pair<int, string>(first: s.size(), second: s.pop());
    println(p.first, p.second, larger(3, 9), larger<f64>(2, 1.5), larger("ab", "b"));
}
```
```text
2 b 9 2.000000 b
```

## 6.6 接口 `interface`

接口列出一组方法签名。`class` 或 `struct` 用 `implements` 声明实现了哪些接口，编译器检查每个方法都存在且签名一致。

- 接口可以作为**泛型约束**：`<T: Shape>`。`class` 和 `struct` 都可以满足约束，调用是静态分发的。
- 接口也可以作为**值的类型**：`let s: Shape = new Circle(1.0);`、`vector<Shape>`。接口值持有一个实现了该接口的对象的引用，方法调用按实际类型分发。只有 `class` 对象可以作为接口值；`struct` 是值类型，不能装进接口值。
- 接口不能继承其他接口，也不能有字段。

```vlang
interface Shape {
    func area() -> f64;
    func name() -> string;
}

class Circle implements Shape {
    let r: f64;
    Circle(r: f64) { this.r = r; }
    func area() -> f64 { return 3.0 * this.r * this.r; }
    func name() -> string { return "circle"; }
}

struct Square implements Shape {
    let side: f64;
    func area() -> f64 { return this.side * this.side; }
    func name() -> string { return "square"; }
}

func describe<T: Shape>(s: T) -> string { return f"{s.name()} {s.area():.1f}"; }

func main() {
    let shapes: vector<Shape> = [new Circle(1.0), new Circle(2.0)];
    let sum = 0.0;
    for s in shapes { sum += s.area(); }
    println(sum, describe(new Circle(1.0)), describe(Square(side: 2.0)));
}
```
```text
15.000000 circle 3.0 square 4.0
```

## 6.7 运算符重载

`class` 和 `struct` 可以用 `operator` 方法定义这些运算符：

| 声明 | 用法 |
|---|---|
| `operator +(o: T) -> R`，以及 `-` `*` `/` `%` | `a + o` |
| `operator -() -> R` | `-a` |
| `operator [](i: I) -> R` | `a[i]` |
| `operator []=(i: I, v: V)` | `a[i] = v` |

- 运算按**左操作数**的类型选择重载，所以 `v * 2.0` 可以定义，`2.0 * v` 不行。同一个运算符可以按参数类型重载多个版本，优先选择精确匹配，其次是唯一的隐式转换。
- `a += b` 等复合赋值自动改写为 `a = a + b`，要求结果类型与 `a` 相同。同时定义了 `[]` 和 `[]=` 时，`x[i] += v` 也可以使用。
- 下标运算只接受一个参数。
- 类的运算符可以被继承，子类用 `override operator` 重写。
- 比较、逻辑、位运算和移位运算符不能重载。

```vlang
struct Vec2 {
    let x: f64;
    let y: f64;
    operator +(o: Vec2) -> Vec2 { return Vec2(x: this.x + o.x, y: this.y + o.y); }
    operator *(k: f64) -> Vec2 { return Vec2(x: this.x * k, y: this.y * k); }
    operator -() -> Vec2 { return Vec2(x: -this.x, y: -this.y); }
}

struct Grid {
    let cells: [9]int;
    operator [](i: int) -> int { return this.cells[i]; }
    operator []=(i: int, v: int) { this.cells[i] = v; }
}

func main() {
    let a = Vec2(x: 1.0, y: 2.0);
    let b = -(a + a * 2.0);
    b += a;
    let g = Grid();
    g[4] = 5;
    g[4] += 1;
    println(b.x, b.y, g[4]);
}
```
```text
-2.000000 -4.000000 6
```

## 6.8 运行时反射

| 表达式 | 结果 |
|---|---|
| `typename(x) -> string` | 对象的实际类名；其他值为 `"int"`（所有整数和 `bool`）、`"float"`、`"string"` 或 `"unknown"` |
| `fieldcount(obj) -> int`、`fieldname(obj, i) -> string` | 字段个数和第 i 个字段的名字；下标越界时为 `""` |
| `methodcount(obj) -> int`、`methodname(obj, i) -> string` | 方法个数和名字 |
| `invoke(obj, name, 实参...) -> int` | 按名字调用参数个数和类型匹配的方法；返回值是整数或浮点数时转换为 `int`，否则为 0。没有任何方法与实参匹配时编译报错；名字在运行期找不到时返回 0 |

`fieldcount` 等只能用于类的对象。反射用于调试和简单的命令分发；常规代码请直接调用方法或使用接口。

```vlang
class Greeter {
    let name: string;
    let times: int;
    Greeter(name: string) { this.name = name; }
    func greet(n: int) -> int {
        println("hello", this.name, n);
        return n * 2;
    }
}

func main() {
    let g = new Greeter("vlang");
    println(typename(g), fieldcount(g), fieldname(g, 0), methodcount(g));
    let other = "wave";
    println(invoke(g, "greet", 21), invoke(g, other, 1));
}
```
```text
Greeter 2 name 1
hello vlang 21
42 0
```
