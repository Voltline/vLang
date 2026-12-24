# Phase 3 方案：值类型与视图

> 状态：**草案，待评审**（2026-12-24）。对应 [roadmap.md](roadmap.md) 第五节的 Phase 3。
> 评审通过前不改编译器。第十节列出需要你拍板的问题，每个问题都附了推荐答案。
> 所有新表示都在 [ABI v1](abi.md) 的扩展规则之内：不改已有字段，只增加内容。

## 一、一句话总结

**加入按值存放的 `struct`、任意元素类型的定长数组、零拷贝的切片 `[]T`，以及带负载的 `enum` 和 `match`。**
`class` 管有身份、要共享的对象；`struct` 管小而多、要连续存放的数据，比如坐标、颜色、协议头和 Vitra 的顶点。

## 二、`struct`：值类型

### 2.1 写法

```vlang
struct Vec3 {
    let x: f32;
    let y: f32;
    let z: f32;

    func dot(o: Vec3) -> f32 { return this.x * o.x + this.y * o.y + this.z * o.z; }
    func scale(k: f32) { this.x *= k; this.y *= k; this.z *= k; }   // 修改调用者手里的那份
}

func main() {
    let a = Vec3(x: 1.0, y: 2.0, z: 3.0);   // 按字段名构造，省略的字段为零值
    let b = a;                              // 复制：b 是独立的一份
    b.scale(2.0);
    println(a.x, b.x);                      // 1 2

    let origin: Vec3;                       // 不写初值就是全零，不是 nil
    let pts: vector<Vec3> = [a, b];         // 元素连续存放，没有额外的对象头
    pts[0].x = 9.0;                         // 原地修改容器里的元素
}
```

### 2.2 规则

- **构造**：`Vec3(x: 1.0, z: 3.0)`，参数必须写字段名，没写的字段是零值。`struct` 没有构造函数和析构函数；需要检查参数时，写一个返回 `struct` 的普通函数。
- **零值**：`let v: Vec3;` 是全零，字符串字段是 `""`，引用字段是 `nil`。
- **复制**：赋值、传参、返回、放进容器，都是复制。字段里的字符串、对象引用和容器由编译器生成的复制函数 retain，生成的销毁函数 release。
- **方法**：`this` 是调用者那一份的地址。在变量、字段或容器元素上调用时，方法里对 `this` 的修改是可见的；在临时值上调用时，改的是临时值。
- **参数**：和 Phase 2 一样，参数是借用的。被调方修改参数时，编译器会先把参数复制到局部变量里，所以调用方看不到修改。
- **嵌套**：`struct` 可以含 `struct`、定长数组和引用，但不能按值含自己。要做递归结构，用 `class`。
- **比较**：Phase 3 不提供 `struct` 的 `==`，需要的话写方法。
- **没有继承**，也不能用 `weak`（`weak` 只用于引用）。

### 2.3 布局控制

```vlang
@packed
struct EthHeader {
    let dst: [6]u8;
    let src: [6]u8;
    let ethertype: u16;
}

@align(16)
struct Mat4 { let m: [16]f32; }

union Bits {            // 所有成员从偏移 0 开始，大小取最大的成员
    let f: f32;
    let u: u32;
}
```

- 默认按 C 规则排列字段，字段顺序就是声明顺序。
- `@packed` 去掉所有填充，`@align(N)` 把对齐提高到 N（2 的幂）。`@packed` 的 `struct` 不能含字符串、引用和容器：计数要原子操作，不能放在没对齐的地址上。
- `union` 只能含标量、定长数组和不含受管字段的 `struct`。读另一个成员就是按位重新解释，不涉及指针，所以是安全的。
- `sizeof(T)`、`alignof(T)`、`offsetof(T, field)` 是 `const usize`，可以用在 `const` 和 `@if` 里。

### 2.4 表示

- 和 C 的结构体相同。在 vLang 函数之间传递时由 LLVM 决定按寄存器还是内存传递。按 C ABI 和 C 函数交换 `struct`，放在 Phase 4（FFI）。
- 含受管字段的 `struct` 有一个编译器生成的 `VlangType`（kind 为已有的 `VALUE`），提供 drop、copy 和 trace。容器和 `class` 字段都靠它管理元素，和 Phase 2 里的元组用的是同一套机制。

## 三、定长数组 `[N]T`

- 元素可以是任意类型：`[4]string`、`[3]Vec3`、`[2, 3]f64`。现在只支持数值元素，并且可以省略元素类型（`[30]` 表示 `[30]int`）。省略的写法改成错误，Fix-It 补上 `int`。涉及 12 个测试文件中的 16 行。
- 值语义：赋值和传参都复制整个数组；大数组要传切片（第四节）。
- 字面量：`let a: [3]int = [1, 2, 3];`。列表字面量的类型由上下文决定，没有上下文时仍然是 `vector`。
- 下标有边界检查，越界就 panic。

## 四、切片 `[]T`

### 4.1 写法

```vlang
func sum(xs: []readonly int) -> int {
    let total = 0;
    for x in xs { total += x; }
    return total;
}

func fill(buf: []byte, value: byte) {
    for (let i = 0; i < buf.len(); i += 1) { buf[i] = value; }
}

func main() {
    let v: vector<int> = [1, 2, 3, 4, 5];
    println(sum(v[1..4]));          // 2 + 3 + 4 = 9，不复制
    println(sum(v[..]));            // 整个 vector

    let raw: [8]byte;
    fill(raw[..], 0xFF);            // 定长数组也能切

    let s = "hello, world";
    let head = s.bytes()[0..5];     // []readonly byte，指向字符串本身的字节
    let word = s[7..12];            // string：复制出 "world"
    let copy = vector<int>(v[0..2]);  // 需要能增长的副本时，显式复制
}
```

### 4.2 规则

- **类型**：`[]T` 可读可写，`[]readonly T` 只读。`readonly` 就是 Phase 1 已有的限定词。`[]T` 可以隐式转成 `[]readonly T`，反过来不行。
- **构造**：对 `vector`、定长数组和切片写 `a[i..j]`、`a[i..]`、`a[..j]`、`a[..]`。区间左闭右开，越界就 panic。
- **操作**：`len()`、`s[i]`、`s[i] = x`（只读切片不行）、`for x in s`、再切 `s[i..j]`。切片不能增长；要增长，用 `vector<T>(s)` 复制出一个 `vector`。
- **字符串**：字符串不可变，所以 `s.bytes()` 返回 `[]readonly byte`，零拷贝。`s[i..j]` 返回新的 `string`（复制）：短字符串复制很便宜，而视图必须让 `string` 的表示多一个偏移。`string(bytes)` 从字节切片复制出字符串。
- **共享**：切片和 `vector` 共用同一个缓冲区，通过任何一方的写入另一方都看得到。`vector` 只在需要扩容时换新的缓冲区，旧的缓冲区由还在用它的切片保活。也就是 Go 的语义：内存始终安全，但扩容之后旧切片看到的是旧数据。
- **线程**：切片和容器一样不加锁，传给 `spawn` 后共享同一个缓冲区。

### 4.3 生命周期：切片里的 owner

切片是 24 字节的值 `{ ptr, len, owner }`，`owner` 是持有这块内存的计数对象，所以切片可以安全地存进字段、容器和闭包里：

| 切的是什么 | `owner` |
|---|---|
| `vector` | 它的元素缓冲区 |
| `class` 对象里的定长数组 | 这个对象 |
| 容器元素里的数组（例如 `v[i].data[..]`） | 容器的缓冲区 |
| 局部变量里的定长数组 | 编译器把这个局部变量放进一个计数的"盒子"里，盒子就是 owner |
| 字符串的 `bytes()` | 这个字符串 |

局部变量只有在被切片时才装盒，代价只落在切片的地方。不装盒的话，切片一旦逃逸就会指向已经失效的栈内存；要防止这一点，只能做逃逸分析并限制切片的用法，规则会复杂得多。

### 4.4 对 Phase 2 的影响

[abi.md](abi.md) 第 5 节写着"`vector` 只在持有缓冲区的唯一引用时才写入它"，这是为写时复制准备的。共享语义需要把这条改成"`vector` 写入共享的缓冲区，只在扩容时更换"。改动只在运行时内部：编译出的代码调用的是 `vlang_vector_*` 函数，并不依赖这条规则，所以已有的程序不受影响，`VlangVector` 和 `VlangBuffer` 的布局也不变。`clear`、`resize` 缩小时，如果缓冲区还被切片引用，就换一个新的空缓冲区，而不是销毁切片还能看到的元素。

### 4.5 表示

```c
typedef struct VlangSlice {
    void*    ptr;     // 第一个元素
    uint64_t len;
    void*    owner;   // 计数对象，或者 NULL（指向静态数据，例如字符串字面量）
} VlangSlice;         // 24 字节，在 vLang 函数之间按借用传递
```

存进容器和字段时使用运行时提供的 `vlang_type_slice` 描述：drop 释放 owner，trace 访问 owner。

## 五、带负载的 `enum` 和 `match`

### 5.1 写法

```vlang
enum Shape {
    Circle(radius: f32),
    Rect(w: f32, h: f32),
    Empty,
}

func area(s: Shape) -> f32 {
    match s {
        case Circle(r) { return 3.14159 * r * r; }
        case Rect(w, h) { return w * h; }
        case Empty { return 0.0; }
    }
}

func main() {
    let shapes: vector<Shape> = [Shape.Circle(radius: 1.0), Shape.Rect(w: 2.0, h: 3.0), Shape.Empty];
    for s in shapes { println(area(s)); }
}
```

### 5.2 规则

- **构造**：`Shape.Circle(radius: 1.0)`，和 `struct` 一样写字段名。没有负载的变体直接写 `Shape.Empty`。
- **读取负载只能通过 `match`**：没有 `s.radius` 这种可能失败的访问。
- **`match`**：
  - 分支写变体名和绑定 `case Rect(w, h)`，`_` 丢弃不需要的字段：`case Rect(w, _)`；
  - 同一分支可以列多个模式：`case Rect(_, _), Empty { ... }`；
  - 对 `enum` 必须**穷举**，或者写 `default`。漏掉变体时编译错误会列出漏掉的是哪些；
  - 也可以对整数、字符串和无负载 `enum` 做 `match`：`case 1, 2 { }`、`case "ls" { }`。这时必须写 `default`；
  - 没有贯穿，每个分支执行完就结束。`break` 和 `continue` 作用于外层循环。
- **值语义**：带负载的 `enum` 和 `struct` 一样复制。不能按值含自己，递归结构（链表、语法树）的节点用 `class`。
- **比较**：无负载的 `enum` 可以 `==`；带负载的 `enum` 只能 `match`。

### 5.3 无负载 `enum` 也变成有类型的

现在 `enum` 的成员是全局的整数常量（`Red`、`os.NOT_FOUND`）。带负载以后成员必须带上类型名，为了只有一种写法，所有 `enum` 统一：

```vlang
enum Color { Red, Green, Blue }
enum Kind: u8 { OTHER, NOT_FOUND = 2, EXISTS }    // 可以指定底层整数类型和取值

let c = Color.Red;
let n: int = c;            // enum 到整数：隐式
let d = Color(2);          // 整数到 enum：显式；不是合法取值时 panic
if (err.kind() == os.Kind.NOT_FOUND) { ... }
```

- 无负载 `enum` 仍然用整数表示（默认 `i32`），可以写 `: u8` 等指定底层类型，可以给成员指定取值。Phase 4 和 C 交换 `enum` 时用得到。
- 迁移：裸成员名 `Red` 报错，Fix-It 改成 `Color.Red`。`os` 模块的 `os.NOT_FOUND` 改成 `os.Kind.NOT_FOUND`，`os.SIGINT` 改成 `os.Signal.SIGINT`。`Signal` 改为显式取值，去掉占位的 `SIGNONE`。

### 5.4 表示

- 无负载：底层整数。
- 带负载：`{ u32 tag; 负载联合 }`，tag 是变体的声明序号，负载按其中最大的对齐。含受管字段时有生成的 `VALUE` 描述，drop 和 copy 按 tag 处理对应的变体。

### 5.5 不引入 `Option` 和 `Result`

错误处理已经有 `(T, error)` 和 `try`，再加 `Result` 就有两种写法。"可能没有值"已经可以表达：引用可以是 `nil`，标量用 `(T, bool)`，例如 `let v, ok = ch.recv();`。所以标准库不加 `Option` 和 `Result`。用户需要时可以用带负载的 `enum` 自己定义。Phase 6 有了泛型以后再评估。

## 六、语法上的统一

`select` 现在写作 `case v = ch.recv(): { ... }` 和 `default: { ... }`，带冒号，块后面还允许分号。`match` 推荐写作 `case P { ... }`，不带冒号，这和"块语句后不写分号"的规则一致。为了只有一种写法，`select` 也改成不带冒号；旧写法报错，Fix-It 去掉冒号。

## 七、ABI 的增量

都按 ABI v1 第 9 节的规则增加，不改已有的布局：

| 新增 | 内容 |
|---|---|
| `struct`、`union`、定长数组 | C 布局；受管时用已有的 kind `VALUE` |
| 切片 | `VlangSlice` 24 字节，运行时新增 `vlang_type_slice` |
| 带负载 `enum` | `{u32 tag; 负载}`，用 kind `VALUE` |
| 装盒的局部变量 | 普通计数对象，kind `VALUE` |
| `vector` | 共享缓冲区的写入规则（4.4），只是行为说明，不改布局 |

`abi.md` 会增加这些表示，`abi_layout_test.c` 会增加 `VlangSlice` 的检查。

## 八、迁移

| 旧写法 | 处理 | 范围 |
|---|---|---|
| 裸 `enum` 成员 `Red` | 编译错误 + Fix-It：`Color.Red` | `test_enum`、`test/modules/utils.vl` |
| `os.NOT_FOUND`、`os.SIGINT` 等 | 编译错误 + Fix-It：`os.Kind.NOT_FOUND`、`os.Signal.SIGINT` | `test_os` 等测试，vOS 的 `ls`、`tee` |
| 省略元素类型的数组 `[30]` | 编译错误 + Fix-It：`[30]int` | 12 个测试文件，16 行 |
| `select` 的 `case ...:` 和 `default:` | 编译错误 + Fix-It：去掉冒号 | 5 个测试文件 |

## 九、实施步骤（评审通过后）

1. 有类型的 `enum`：限定名、显式取值、底层类型、`int` 和 `enum` 之间的转换。迁移测试、`os` 模块和 vOS。
2. 定长数组扩展到任意元素类型；`sizeof`、`alignof`、`offsetof`。
3. `struct`：布局、构造、零值、方法、复制和销毁、容器和字段里的存放、`@packed`、`@align`；`union`。
4. 切片：运行时（`VlangSlice`，按 4.4 修改 `vector` 的规则）、局部变量装盒、`readonly`、`for-in`、`s.bytes()`、`string(bytes)`。
5. 带负载的 `enum` 和 `match`，包括穷举检查；`select` 去掉冒号。
6. `os` 加上基于切片的接口：`File.read_into(buf: []byte) -> (int, error)`、`File.write_bytes(data: []readonly byte) -> error`。现有返回 `string` 的接口保留。
7. 文档：`abi.md` 增量、README 和测试；跑 `make test`、ASan 和 vOS smoke 测试。

每一步单独提交，每一步都能单独使用。

## 十、需要你决定的问题

| # | 问题 | 推荐 | 备选 |
|---|---|---|---|
| 1 | `struct` 怎么构造 | **`Vec3(x: 1.0, y: 2.0)`**，必须写字段名，省略的为零 | `Vec3{x: 1.0}`（在 `for x in v {` 处有语法歧义）；或者按位置 `Vec3(1.0, 2.0, 3.0)` |
| 2 | `struct` 能否有构造函数和析构函数 | **都没有**，构造只有一种写法，资源放在 `class` 里 | 允许构造函数；允许析构函数（需要移动语义，复杂很多） |
| 3 | 切片和 `vector` 的关系 | **共享缓冲区（Go 语义）**，扩容时换缓冲区 | 切片只读，写入只能通过 `vector` |
| 4 | 切片局部数组 | **被切片的局部变量自动装盒** | 不装盒，禁止这类切片逃逸（要做逃逸分析） |
| 5 | 字符串 | **`s.bytes()` 是只读视图，`s[i..j]` 复制成新字符串** | `s[i..j]` 也是视图（`string` 的表示要加偏移，改 ABI） |
| 6 | `enum` 成员的写法 | **一律 `Color.Red`**，`enum` 隐式转整数，整数转 `enum` 要显式 | 无负载的保留裸名字，带负载的才加类型名（两种写法） |
| 7 | `match` 是语句还是表达式 | **只是语句**，和 `if` 一致 | 也可以做表达式：`let a = match s { ... }` |
| 8 | `select` 的冒号 | **去掉，与 `match` 统一** | 保留；`match` 也写成 `case P: { }` |
| 9 | `Option` / `Result` | **不加**，保持 `(T, error)` 和 `try` | 在标准库里加 `Result` |
| 10 | `os` 的字节接口 | **Phase 3 就加**（第九节第 6 步） | 留到 Phase 4 |
