# Phase 3 方案：值类型与视图

> 状态：**已完成**（2026-12-24）。对应 [roadmap.md](roadmap.md) 第五节的 Phase 3。
> 第十节的问题都按推荐答案执行；视图的设计见第四节。
> 所有新表示都在 [ABI v1](abi.md) 的扩展规则之内：不改已有字段，只增加内容。

## 一、一句话总结

**加入按值存放的 `struct`、任意元素类型的定长数组、零拷贝的视图 `span<T>`，以及带负载的 `enum` 和 `match`。**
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
- 值语义：赋值和传参都复制整个数组；大数组要传 `span`（第四节）。
- 字面量：`let a: [3]int = [1, 2, 3];`。列表字面量的类型由上下文决定，没有上下文时仍然是 `vector`。
- 下标有边界检查，越界就 panic。

## 四、视图 `span<T>`

### 4.1 要解决的问题

函数常常只需要"借用一段连续的数据"：求一段元素的和、把文件内容读进缓冲区、处理一批顶点。现在只能传整个 `vector`，而且有三个问题：

- 只处理其中一段时，要么先复制一份，要么给每个函数加"起点、长度"参数；
- 数据在定长数组里时传不进去；
- `os` 只能每次返回新字符串，不能把内容填进调用方已有的缓冲区。

`span<T>` 是一段连续元素的视图：它不拥有数据，只记录从哪里开始、有多少个。一个接收 `span<T>` 的函数，可以处理 `vector`、定长数组和字符串里的数据，不需要复制。

### 4.2 写法

```vlang
func sum(xs: span<readonly int>) -> int {
    let total = 0;
    for x in xs { total += x; }
    return total;
}

func fill(buf: span<byte>, value: byte) {
    for (let i = 0; i < buf.len(); i += 1) { buf[i] = value; }
}

func main() {
    let v: vector<int> = [1, 2, 3, 4, 5];
    println(sum(v.span()));          // 整个 vector，不复制
    println(sum(v.span(1, 3)));      // 从下标 1 开始的 3 个元素：2 + 3 + 4 = 9

    let buf: [4096]byte;
    fill(buf.span(), 0);             // 定长数组也一样
    let n = try file.read_into(buf.span());
    println(checksum(buf.span(0, n)));

    let head = "hello".bytes();      // span<readonly byte>，指向字符串本身的字节
    let copy = vector<int>(v.span(0, 2));   // 需要长期保存时，显式复制成 vector
}
```

写法沿用已有的风格：类型名和 `vector<T>` 一样带尖括号，`span(pos, count)` 和字符串的 `substr(pos, len)` 一样是"起点加个数"。不引入新的类型语法和区间语法。

### 4.3 规则

- **类型**：`span<T>` 可读可写，`span<readonly T>` 只读。`readonly` 就是 Phase 1 已有的限定词。`span<T>` 可以隐式转成 `span<readonly T>`，反过来不行。
- **构造**：`vector`、定长数组和 `span` 都有 `span()`（全部）和 `span(pos, count)`（一段）。`pos + count` 超出长度时 panic。`deque`、`map` 不是连续存放的，没有 `span`。
- **操作**：
  - `len()`、`s[i]`（越界时 panic）、`s[i] = x`（只读的不行）、`for x in s`；
  - `s.span(pos, count)` 再取一段。
  - 不能增长。要增长，用 `vector<T>(s)` 复制出一个 `vector`。
  - 批量写入（后来为 vOS 图形服务加的）：`s.fill(x)` 把每个元素设为 `x`；`s.copy_from(src)` 把 `src` 的全部元素复制到 `s` 的开头，两者可以重叠（memmove），`src` 比 `s` 长时 panic。元素按字节复制，所以只能用于不含字符串、对象等受管字段的类型。例如合成窗口：`screen.span(y * w + x, n).copy_from(win.span(y * n, n))`。
  - 字节编解码：`span<byte>` 上的 `read_u16/i16/u32/i32/u64/i64(offset)` 和 `write_u16/.../i64(offset, v)`，一律小端、不要求对齐，越界时 panic。`vector<byte>` 先调用 `.span()`。
  - 不检查边界的访问用 `unsafe { s.raw_ptr().offset(i).read() }`。
- **字符串**：字符串不可变，所以 `s.bytes()` 返回 `span<readonly byte>`，不复制。`string(bytes)` 从字节复制出新字符串；取子串仍然用已有的 `substr`。
- **只能借用**（和 C# 的 `Span<T>`、Swift 的 `Span` 相同）：
  - `span` 只能作函数参数、局部变量和返回值；
  - 不能存进 `class` 或 `struct` 的字段、容器，不能被匿名函数或 `spawn` 捕获；
  - 局部变量的 `span` 不能比它所指的局部数组活得更久：比如在外层声明 `span`，却指向内层块里的数组，编译器会报错。
  - 返回的 `span` 不能指向本函数的局部内存（局部定长数组、按值传入的 struct 参数和局部 struct 里的数组，以及 struct 方法里 `this` 的数组）。调用返回 `span` 的函数时，结果被看作可能指向任何一个作为实参传入的 `span` 所指的内存，所以 `id(a.span())` 这类中转也会检查。（2026-12-25 放开：返回的 `span` 带着 owner 的一个引用，从 `vector`、对象字段、`Mapping` 取的视图本来就能比函数活得久。）
  - `unsafe` 中 `rawptr<T>(addr).as_span(n, owner)` 的第二个参数指定持有这块内存的对象，例如 `sys.Mapping`；这样得到的 `span` 和其他有 owner 的视图一样可以返回。

  这些都在编译期检查。要长期保存数据就用 `vector`，用途分得很清楚：`vector` 拥有数据，`span` 只是借来看一下。

### 4.4 为什么这样设计

和其他语言比较：

| 语言 | 视图 | 能否随意存放 | 原数据搬家（扩容）后 |
|---|---|---|---|
| C++ | `std::span` | 能 | 视图失效，再用就是未定义行为 |
| Go | 切片 `[]T` | 能 | 视图看到旧数据；`append` 还可能改写共享的数据 |
| Rust | `&[T]` | 受生命周期约束 | 编译期禁止视图存在时修改原数据，需要整套借用检查 |
| C# / Swift | `Span<T>` / `Span` | **不能，只能在栈上** | 很少发生；需要存放时用另一个类型（C# 的 `Memory<T>`） |
| **vLang** | `span<T>` | **不能，只能借用** | 不会崩溃：最坏只看到旧数据 |

- 只借用的规则简单，不需要生命周期标注，又覆盖了主要用途：把缓冲区借给函数读写。
- "扩容后看到旧数据"只可能在同一个函数里发生（先取 `span`，再让原 `vector` 扩容），而且不会造成内存错误（见 4.5）。
- 以后如果确实需要能存放的视图，可以像 C# 那样另加一个类型，不影响 `span`。
- C++ 的 `std::ranges` 更通用：任何可遍历的东西都是 range，还能串起惰性的变换。它依赖泛型和接口，放在 Phase 6。到那时 `for x in ...` 可以扩展到任何可遍历的类型，`span` 是其中最简单的一种。

### 4.5 生命周期：`span` 里的 owner

`span` 内部是 24 字节的 `{ ptr, len, owner }`，`owner` 是持有这块内存的计数对象：

| 取 `span` 的地方 | `owner` |
|---|---|
| `vector` | 它的元素缓冲区 |
| `class` 对象里的定长数组 | 这个对象 |
| 容器元素里的数组（例如 `v[i].data.span()`） | 容器的缓冲区 |
| 字符串的 `bytes()` | 这个字符串 |
| 局部变量里的定长数组 | `NULL`：编译器保证 `span` 不比数组活得久（4.3） |

- 作参数的 `span` 是借用的，和 Phase 2 的引用参数一样，由调用方保证 owner 存活。
- 局部变量的 `span` 持有 owner 的一个引用。所以即使原来的 `vector` 被重新赋值或扩容，旧缓冲区也还在，`span` 不会指向已释放的内存。

### 4.6 对 Phase 2 的影响

[abi.md](abi.md) 第 5 节写着"`vector` 只在持有缓冲区的唯一引用时才写入它"，这是 Phase 2 为写时复制准备的。有了 `span`，要改成"`vector` 写入共享的缓冲区，只在扩容时更换"，否则函数通过 `span` 写入的内容，原来的 `vector` 就看不到了。

- 改动只在运行时内部：编译出的代码调用的是 `vlang_vector_*` 函数，并不依赖这条规则。所以已有的程序不受影响，`VlangVector` 和 `VlangBuffer` 的布局也不变。
- `clear`、`resize` 缩小时，如果缓冲区还被 `span` 引用，就换一个新的空缓冲区，而不是销毁 `span` 还能看到的元素。

### 4.7 表示

```c
typedef struct VlangSpan {
    void*    ptr;     // 第一个元素
    uint64_t len;
    void*    owner;   // 计数对象，或者 NULL（局部数组、字符串字面量）
} VlangSpan;          // 24 字节，只出现在参数和局部变量里
```

`span` 永远不会存进堆，所以不需要类型描述。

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
| `span` | `VlangSpan` 24 字节，只出现在参数和局部变量里，不需要类型描述 |
| 带负载 `enum` | `{u32 tag; 负载}`，用 kind `VALUE` |
| `vector` | 共享缓冲区的写入规则（4.6），只是行为说明，不改布局 |

`abi.md` 会增加这些表示，`abi_layout_test.c` 会增加 `VlangSpan` 的检查。

## 八、迁移

| 旧写法 | 处理 | 范围 |
|---|---|---|
| 裸 `enum` 成员 `Red` | 编译错误 + Fix-It：`Color.Red` | `test_enum`、`test/modules/utils.vl` |
| `os.NOT_FOUND`、`os.SIGINT` 等 | 编译错误 + Fix-It：`os.Kind.NOT_FOUND`、`os.Signal.SIGINT` | `test_os` 等测试，vOS 的 `ls`、`tee` |
| 省略元素类型的数组 `[30]` | 编译错误 + Fix-It：`[30]int` | 12 个测试文件，16 行 |
| `select` 的 `case ...:` 和 `default:` | 编译错误 + Fix-It：去掉冒号 | 5 个测试文件 |

## 九、实施步骤

1. 有类型的 `enum`：限定名、显式取值、底层类型、`int` 和 `enum` 之间的转换。迁移测试、`os` 模块和 vOS。
2. 定长数组扩展到任意元素类型；`sizeof`、`alignof`、`offsetof`。
3. `struct`：布局、构造、零值、方法、复制和销毁、容器和字段里的存放、`@packed`、`@align`；`union`。
4. `span`：运行时（按 4.6 修改 `vector` 的规则）、`span()` 和 `span(pos, count)`、`readonly`、`for-in`、只借用的编译期检查、`s.bytes()`、`string(bytes)`、`vector<T>(s)`。
5. 带负载的 `enum` 和 `match`，包括穷举检查；`select` 去掉冒号。
6. `os` 加上基于 `span` 的接口：`File.read_into(buf: span<byte>) -> (int, error)`、`File.write_bytes(data: span<readonly byte>) -> error`。现有返回 `string` 的接口保留。
7. 文档：`abi.md` 增量、README 和测试；跑 `make test`、ASan 和 vOS smoke 测试。

每一步单独提交，每一步都能单独使用。

## 十、评审结论（均按推荐）

| # | 问题 | 推荐 | 备选 |
|---|---|---|---|
| 1 | `struct` 怎么构造 | **`Vec3(x: 1.0, y: 2.0)`**，必须写字段名，省略的为零 | `Vec3{x: 1.0}`（在 `for x in v {` 处有语法歧义）；或者按位置 `Vec3(1.0, 2.0, 3.0)` |
| 2 | `struct` 能否有构造函数和析构函数 | **都没有**，构造只有一种写法，资源放在 `class` 里 | 允许构造函数；允许析构函数（需要移动语义，复杂很多） |
| 3 | 视图的写法和规则 | **已定**：`span<T>` 和 `span(pos, count)`，只能作参数和局部变量（第四节） | — |
| 4 | 字符串的视图 | **`s.bytes()` 是只读视图，取子串仍用 `substr`** | 字符串也有可写的视图（字符串就不再是不可变的） |
| 5 | `enum` 成员的写法 | **一律 `Color.Red`**，`enum` 隐式转整数，整数转 `enum` 要显式 | 无负载的保留裸名字，带负载的才加类型名（两种写法） |
| 6 | `match` 是语句还是表达式 | **只是语句**，和 `if` 一致 | 也可以做表达式：`let a = match s { ... }` |
| 7 | `select` 的冒号 | **去掉，与 `match` 统一** | 保留；`match` 也写成 `case P: { }` |
| 8 | `Option` / `Result` | **不加**，保持 `(T, error)` 和 `try` | 在标准库里加 `Result` |
| 9 | `os` 的字节接口 | **Phase 3 就加**（第九节第 6 步） | 留到 Phase 4 |
