# Phase 2 方案：内存模型与 ABI v1

> 状态：**已通过并实现**（2026-12-24）。第九节的问题都按推荐答案执行。
> ABI 的规范版本是 [abi.md](abi.md)；本文件保留设计理由。实现与草案不同的地方列在第十节。

## 一、一句话总结

**所有堆上的东西都用引用计数，最后一个引用消失就立刻析构；`class` 一律是引用类型；去掉 `*T`、`&`、`delete` 和 GC。**
只有出现环时才需要用 `weak`，或者由可选的环回收器兜底。

## 二、语言层面的变化（附示例）

### 2.1 `class` 一律是引用类型，`*T` 去掉

```vlang
class Node {
    let value: int;
    let next: Node;            // 引用，默认 nil
    Node(v: int) { this.value = v; }
    ~Node() { println("drop", this.value); }
}

func main() {
    let a = new Node(1);       // a 的类型是 Node（以前是 *Node）
    a.next = new Node(2);
    let b = a;                 // b 和 a 指向同一个对象，计数 +1
    a = nil;                   // 计数 -1，b 还在，不析构
    b = nil;                   // 计数归零：打印 "drop 1"，然后 "drop 2"
}
```

- 写 `T` 就是引用，`new T(...)` 返回 `T`，零值是 `nil`。
- 访问 `nil` 的字段或调用它的方法，会 panic 并报出源码位置，不会段错误。
- 以前按值使用的类（`let p: Point;`）没有了：需要按值、需要固定布局的数据，用 Phase 3 的 `struct`。
- 继承和多态写法不变，只是去掉了 `*`：`let a: Animal = new Dog("rex");`。

### 2.2 `weak` 引用

```vlang
class Tree {
    let parent: weak Tree;         // 不增加计数
    let children: vector<Tree>;
    Tree() { this.children = []; }

    func add(child: Tree) {
        child.parent = this;       // 引用赋给 weak 槽位，自动转换
        this.children.push(child);
    }

    func root_name() -> string {
        let p = this.parent.get(); // 返回 Tree（强引用）或 nil
        if (p == nil) { return "root"; }
        return p.root_name();
    }
}
```

- `weak T` 只能修饰 `class` 类型的变量、字段和容器元素，`string` 和容器不能。
- 读取只有一种写法：`.get()`，返回 `T` 或 `nil`。`weak` 不能直接访问成员，这样"可能已经释放"的检查一定写在代码里。
- 对象释放后，所有指向它的 `weak` 都会变成 `nil`。

### 2.3 `delete` 去掉，统一用 `x = nil`

roadmap 原本让 `delete` 改成"释放这个变量的引用并置 `nil`"，可这和 `x = nil;` 完全相同。按"一种写法"的原则，`delete` 整个去掉，也不引入 `drop(x)`：

```vlang
delete conn;      // 错误：delete 已移除。Fix-It: conn = nil;
conn = nil;       // 唯一写法；如果这是最后一个引用，析构函数在这一行运行
```

析构函数 `~T()` 保留，在计数归零的那一刻同步运行，顺序和以前一样，先派生类再基类。

### 2.4 去掉 `&`、`*p` 和 `new T[n]`

这些只在 9 个测试文件里出现过，vOS 的程序都没有用到：

| 旧写法 | 新写法 |
|---|---|
| `let a: *int = new int[n];` | `let a: vector<int> = vector<int>(n);` |
| `swap(&a, &b);` | 多返回值：`a, b = swap(a, b);` |
| `let p: *Animal = &d;` | 对象本来就是引用：`let p: Animal = d;` |

裸指针在 Phase 4 以 `unsafe` 内的 `rawptr<T>` 回来，和受管引用严格分开。这样受管代码里不存在内部指针，运行时不必支持它。

### 2.5 `string`：共享，不可变，写时复制

```vlang
let a = read_big_file();    // 1 MB
let b = a;                  // 只加计数，不复制
list.push(a);               // 同上
let s = "";
for line in lines { s += line; }   // s 是唯一持有者：原地追加，均摊 O(1)
```

语义不变，字符串依旧像值一样用，只是不再深拷贝。修改操作（`+=`、拼接）在当前持有者是唯一引用时原地进行，否则先复制再改。

### 2.6 `spawn` 和 `channel`

捕获规则不变，依旧按值捕获。区别只在于：字符串和对象不再复制，也不再钉住，改为计数 +1。

**数据竞争规则**：两个线程同时访问同一个引用槽位（对象字段、容器元素），而其中至少一个在写，这就是数据竞争，结果未定义。这和"容器不加锁"是同一条规则；Phase 5 再用编译期检查堵上。通过 `channel` 传递引用是安全的。

### 2.7 `std` 里的 GC 函数改名

| 旧 | 新 |
|---|---|
| `gc_collect()` | `collect_cycles()` |
| `gc_count()` | `live_objects()` |
| `gc_stats()` | `memory_stats()` |
| `gc_set_threshold(n)` | `set_cycle_threshold(n)` |
| `gc_pause()` / `gc_resume()` | `pause_cycles()` / `resume_cycles()`（帧循环里用） |

## 三、所有权规则（编译器视角）

1. **局部变量**拥有一个引用。离开作用域、被重新赋值或置 `nil` 时释放。
2. **参数是借用的**：调用方保证调用期间对象存活，被调方不释放；如果被调方要把参数存起来，自己 retain。
   - 调用方传入**局部变量**时不需要额外计数：被调方改不了调用方的局部变量，闭包是按值捕获的。
   - 传入**字段、容器元素、全局变量或临时值**时，调用方在调用前后做 +1/-1。否则 `f(this.child)` 里如果把 `this.child` 置空，参数就悬空了。
   - 例外：从局部变量或形参出发的**字段链**（`t.left`、`a.b.c`），如果编译器能证明被调函数（连同它调用的函数）不给字段、元素、全局变量赋值，不调用会改写容器的方法，也不 `new`、不建闭包、不调用函数值、方法或 extern 函数，就不做 +1/-1：没人能改写字段，链上每一环都一直由前一环持有。证不出来时照常计数。`bench/trees.vl` 因此从每次递归两对计数降到零。
3. **返回值**带一个引用（+1），由调用方接管。
4. **移动**：变量最后一次使用时，直接把引用交出去，不做增减。这只是优化，不影响 ABI。
5. **容器的运行时接口也按借用传元素**：`push` 内部 retain，`pop` 返回 +1，`get` 返回槽位地址，借用到下一次修改容器为止。参数统一借用，没有例外。
6. **析构函数里不能让 `this` 逃逸**：析构结束后计数如果不是 0，就 panic（对象在析构中复活）。

## 四、ABI v1 的表示

所有布局按 C 规则对齐，同时适用于 RV64、AArch64 和 x86-64 宿主机。指针 8 字节。

### 4.1 对象头（16 字节，位于载荷之前）

```c
typedef struct VlangHeader {
    uint32_t         strong;  // 强引用数，原子操作
    uint32_t         flags;   // VLANG_F_*，原子操作
    const VlangType* type;
} VlangHeader;
// 引用 = 载荷地址；nil = NULL；头部在 ref - 16
```

- 引用指向载荷而不是头部，所以 `string` 可以直接当 `char*` 传给 C。
- `strong` 用 32 位。达到 `0xFFFFFFFF` 时饱和，对象变成永生（泄漏，但不出错），不会回绕。
- `flags`：`IMMORTAL`（静态对象，比如字符串字面量，retain/release 直接返回）、`WEAK`（有 weak 指向它）、`BUFFERED` 和颜色位（环回收器用）、`DROPPED`、`SHARED`（预留，以后做"未共享时用非原子计数"）。其余 24 位预留。

### 4.2 `VlangType`（类型描述）

```c
struct VlangType {
    uint32_t    abi_version;   // = 1
    uint32_t    kind;          // PLAIN, REF, STRING, OBJECT, VECTOR, MAP, ...
    uint64_t    size, align;   // 值的大小；0 = 变长（分配时给出）
    void      (*drop)(void* value);                       // 释放值持有的东西；NULL = 无
    void      (*copy)(void* dst, const void* src);        // 复制并 retain；NULL = memcpy
    void      (*trace)(void* value, VlangVisitFn, void*); // 枚举可能成环的引用；NULL = 不会成环
    const char*        name;
    const void*        reflect;  // 反射信息（字段名、方法名），没有时为 NULL
    void* const*       methods;  // 虚函数表；不是 class 时为 NULL
    const VlangType*   base;     // 基类；没有时为 NULL
    void*              reserved[4];
};
```

同一个结构既描述"堆上的载荷"，也描述"容器或字段里的一个槽位"。比如 `vlang_type_ref` 描述一个存着引用的槽位，它的 `drop` 就是 release。

和 roadmap 初稿相比的调整：
- **虚函数表放进 `VlangType`**，对象里不再存 vtable 指针，每个对象省 8 字节。虚调用从一次加载变成两次（`ref→header.type→methods[i]`），`final` 方法和非虚调用不受影响。
- 新增 `base`，留给以后的向下转型和 `interface`。
- 去掉 `clone_for_cow`：只有 `string` 用写时复制，而运行时本来就认识它。
- **`trace` 为 NULL 表示"不可能成环"**。编译器在类型图上计算：一个类型只有在能直接或间接引用到自己，或者引用到非 `final` 的类时，才生成 `trace`。只含整数和字符串的类，它的对象永远不会进入环回收器的候选队列，几乎零开销。

### 4.3 各类值的表示

| 类型 | 表示 | 大小 |
|---|---|---|
| 标量、无负载 `enum` | 同 C | — |
| `string` | 引用，指向 `{ len: u64, cap: u64, bytes[cap+1] }`，以 `\0` 结尾；`NULL` 等同于 `""` | 8 |
| `class` 对象 | 引用，载荷 = 基类字段 + 本类字段 | 8 |
| `weak T` | 引用，指向一个内部的 weak 单元（布局不公开，只通过函数访问） | 8 |
| 闭包、函数值 | `{ fn: *code, env: 引用或 NULL }`，第一个参数传 env | 16 |
| 定长数组 `T[N]` | 内联的 N 个元素，值类型 | N×size |
| `vector<T>`、`deque<T>` | 引用，载荷布局冻结（见 4.4） | 8 |
| `map`、`queue`、`channel` | 引用，载荷不公开，只通过运行时函数访问 | 8 |
| 多返回值 `(A, B)` | C 结构体 `{A; B;}`，按目标平台的 C ABI 返回 | — |
| `error` | 引用（`error` 类的对象），成功时是 `NULL` | 8 |
| 切片 `[]T`（Phase 3） | `{ ptr: *T, len: u64, owner: 引用 }` | 24 |

### 4.4 `vector` 的载荷，以及为什么切片是 24 字节

```c
typedef struct {
    const VlangType* elem;   // 元素的类型描述：复制、销毁、追踪都靠它
    void*            buf;    // 元素缓冲区，本身也是一个计数对象
    uint64_t         len, cap;
} VlangVector;
```

缓冲区单独做成计数对象，是为了 Phase 3 的切片能**安全地零拷贝**：

```vlang
let v: vector<int> = [1, 2, 3];
let s = v[0..2];       // s.owner 持有 v 的缓冲区
v.push(4);             // 扩容：v 换了新缓冲区，旧的由 s 保活
println(s[1]);         // 依旧是 2，不会悬空
```

如果切片只有 16 字节、不带 owner，`vector` 一扩容切片就悬空。要避免这种情况，只能禁止切片存进字段和容器，规则复杂得多。代价是：24 字节的结构在 RV64、AArch64 和 x86-64 的 C ABI 下都按内存传递，而不是放进寄存器。

Vitra 的用法也一样：`mmap` 得到的切片，owner 是一个映射对象，它析构时 `munmap`。

### 4.5 调用约定与名字修饰

- 调用约定用目标平台的 C 调用约定，引用参数是借用，返回值 +1（第三节）。
- 名字修饰：`vl_` 后接按长度前缀的各段，避免下划线引起歧义：
  - `net.http.get` → `vl_3net4http3get`
  - 方法 `os.File.read` → `vl_2os4File4read`
  - 泛型实例（Phase 6）追加 `G<个数><类型>…`，例如 `vl_3max` 的 `i64` 实例 → `vl_3maxG1l`
  - 类型码：`i8 a`、`i16 s`、`i32 i`、`i64 l`、`u8 h`、`u16 t`、`u32 j`、`u64 m`、`f32 f`、`f64 d`、`bool b`、`string S`，类名按长度前缀写出
- 目前整个程序编译成一个 LLVM 模块，函数都是内部链接，所以修饰规则现在只影响 FFI 和以后的分别编译（Phase 7）。`main` 不变。

### 4.6 运行时符号、分层与版本

- **`libvlangrt-core`**：计数、weak、字符串、容器、panic、分配器接口。不依赖 libc 和 pthread，锁用原子自旋锁实现。
- **`libvlangrt-hosted`**：环回收器、线程和 `spawn`、`channel`、`os`、`net`。
- 分配器接口 v1 就定下来（Phase 4 才开放给用户替换）：

  ```c
  typedef struct { void* (*alloc)(uint64_t size, uint64_t align, void* ctx);
                   void  (*free)(void* p, uint64_t size, void* ctx); void* ctx; } VlangAllocator;
  void vlang_set_allocator(const VlangAllocator*);   // 只能在第一次分配前调用
  ```

- panic：打印信息，调用可替换的 `vlang_panic_handler`，然后 `abort`。不展开栈，`defer` 不会运行。
- 版本：运行时导出 `__vlang_abi_v1`，每个编译出的程序都引用它，链接到不匹配的运行时会直接失败。`VlangType.abi_version` 也带版本号。
- 冻结之后只能增加函数、`kind`、`flags` 位，以及使用 `reserved` 字段。

## 五、环回收器

- 算法：同步的 trial deletion（Bacon 和 Rajan，2001）。不需要根栈、不需要写屏障。
- **候选**：计数减少但没归零、并且类型有 `trace` 的对象，才进入候选队列。
- **何时运行**：
  - 分配时候选数超过阈值；
  - 调用 `collect_cycles()`。

  `pause_cycles()` 可以让帧循环里不发生回收。
- 只有在没有 `spawn` 任务运行时才会回收。回收器要临时改动计数，有任务时改动会和其他线程冲突。这是 v1 的已知限制：服务器类程序里如果一直有任务在跑，环就会一直留着，要靠 `weak` 避免成环。以后做"安全点上暂停所有线程"，用的都是预留的标志位，ABI 不变。
- freestanding 配置不带回收器，有环就是泄漏；测试里用 `live_objects()` 来发现。

## 六、对现有未提交草稿的评审

`runtime/vlang_abi.h` 和 `vlang_rc.c` 的大方向和本方案一致：16 字节对象头、类型描述、trial deletion、weak 单元。代码写得很清楚。需要改的地方：

1. **候选队列有全局锁**。`possible_root` 每次都要拿 `roots_lock`，这正是要从 GC 里去掉的那种全局锁。应改成先用 CAS 设置 `BUFFERED` 标志位（大多数情况在这里就返回了），再放进每个线程自己的缓冲区。
2. **析构中复活没有检查**。`destroy` 不管析构后计数是多少都会释放，`this` 被存起来就会变成释放后使用。应改为 panic（第三节第 6 条）。
3. **计数溢出没有处理**。需要做 4.1 说的饱和。
4. **`live_bytes` 的统计不对称**。`vlang_alloc` 传入的 `size` 和 `type->size` 不同时，分配和释放计入的字节数不一样。
5. **直接调用 `calloc`、pthread 和 `fprintf`**。应改为分配器接口加 core/hosted 分层（4.6）。
6. **类型描述**：补上 `methods` 和 `base`。VALUE（按值存放的类实例）和 BOX（被取地址的变量）这两个 kind 在本方案里不需要了，因为按值的类和 `&` 都去掉了。
7. **容器改到一半**：`vector`/`deque`/`queue` 已经改用元素类型描述，`map`、`channel` 还没改，而 `vlang_gc.h` 已经被去掉了。现在 `vector`、`deque`、`queue`、`map`、`channel` 都编译不过（`cc -fsyntax-only` 分别报 6、6、2、20、8 个错误），只有 `vlang_rc.c` 能编译。这些改动保留为未提交状态，不进 `main`，等方案确定后接着改。

## 七、迁移

| 旧写法 | 处理 | 涉及范围（vLang 测试 + bench + vOS） |
|---|---|---|
| `*T`（T 是类） | 编译错误 + Fix-It：去掉 `*` | 38 个文件，138 行 |
| `let p: T;`（按值的类局部变量） | 编译错误 + Fix-It：`let p = new T();` | 约 14 处，都在测试里 |
| 按值赋值、复制类 | **语义变成共享**，编译器查不出来，要人工审查 | 同上 14 处的上下文 |
| 类字段的类型是类（以前内嵌） | 变成引用，默认 `nil`，要在构造函数里赋值 | 要逐个审查 |
| `delete x;` | 编译错误 + Fix-It：`x = nil;` | 7 个文件，12 行 |
| `&x`、`*p`、`new T[n]`、`*int` | 编译错误，提示用 `vector` 或多返回值 | 9 个文件 |
| `std.gc_*` | 编译错误 + Fix-It：新名字 | 约 15 处 |

vOS 上的程序（`ls`、`cat`、`tree`、`cli` 等）只用到 `*T`，加上 `new`，只需要去掉 `*`，可以机械迁移。GC 专用的测试（`test_gc*`、`test_delete_*`）改写成计数、weak 和环回收的测试。

## 八、实施步骤（评审通过后）

1. `docs/abi.md`：把第四节写成规范，再加上 C 端的布局测试（`sizeof` 和 `offsetof` 对照）。
2. 运行时 core 和 hosted：在草稿的基础上按第六节修改；`string`、`map`、`channel` 改到新模型；单元测试，包括多线程计数和 weak 的压力测试。
3. 编译器：
   - 生成 `VlangType` 和 drop/copy/trace 函数；
   - 生成计数代码，最后一次使用时移动；
   - 实现 `weak`；
   - 删除根栈、临时根、写屏障和钉住；
   - 实现第七节的诊断和 Fix-It。
4. 迁移 vLang 测试、`bench` 和 vOS 的 `.vl` 程序，跑 `make test` 和 vOS smoke 测试。
5. 和旧 GC 对比性能：吞吐、内存峰值、延迟分布，宿主机和 vOS 上都测。
6. 删除 `vlang_gc.c`，冻结 ABI v1。

## 九、需要你决定的问题

| # | 问题 | 推荐 | 备选 |
|---|---|---|---|
| 1 | `delete` 怎么处理 | **去掉，统一 `x = nil`** | 保留 `delete x` 作为 `x = nil` 的别名；或者换成 `drop(x)` |
| 2 | `*T`、`&`、`new T[n]` | **Phase 2 全部去掉**，Phase 4 以 `unsafe` 里的 `rawptr<T>` 回来 | 保留成受管的内部指针（需要装箱变量，运行时复杂很多） |
| 3 | 切片的表示 | **24 字节，带 owner**，安全零拷贝 | 16 字节、只能借用，不能存进字段和容器 |
| 4 | 虚函数表的位置 | **放进 `VlangType`**，每个对象省 8 字节 | 每个对象带 vtable 指针，虚调用少一次加载 |
| 5 | 引用能不能为 `nil` | **v1 可以为 `nil`**，访问 `nil` 就 panic；是否引入 `T?` 和非空类型，在 Phase 3 和 `Option` 一起评估 | 现在就区分 `T` 和 `T?` |
| 6 | `weak` 的读取 | **只能用 `.get()`** | 允许直接访问成员，失效时 panic |

## 十、实现与草案的差异

1. **函数值是单个对象**，而不是 16 字节的 `{fn, env}`：载荷第一个字段是代码地址，后面是捕获的变量；普通函数取值得到静态的永生对象。函数值因此和其他引用一样是 8 字节（[abi.md](abi.md) 第 6 节）。
2. **容器插入临时值时直接移交引用**，不做多余的 retain/release；运行时接口本身仍按借用传入（第三节第 5 条）。
3. **类的局部变量默认为 `nil`**：`let p: T;` 不报错，只是一个空引用，访问成员时 panic 并给出位置。迁移时这些地方都改成了 `let p = new T();`。
4. **只冻结 `vector` 的载荷**：`deque` 的载荷和 `map`、`queue`、`channel` 一样不公开，只通过运行时函数访问。
5. **传给 C 的字符串**：传 `ref + 16`，`ref` 为 `NULL` 时传 `""`；C 返回的 `char*` 由 `vlang_string_from_cstr` 复制。
6. **名字修饰（4.5）还没有实现**：整个程序仍是一个模块，函数都是内部链接，等到 Phase 7 分别编译时再做。
7. **trace 的判断**比 4.2 写的更精确：只看强引用边能否回到自身或者到达函数值，`weak` 字段和字符串不算边；子类会计入基类引用可能指向的类型。
8. **环回收与线程**：如第五节所说，有 `spawn` 任务运行时回收推迟；`vlang_runtime_shutdown` 在退出时做最后一次回收。

## 十一、与旧 GC 的对比

`bench/*.vl` 的六个程序分别用旧编译器（f0af722，追踪式 GC）和新编译器以 `-O2` 编译，输出逐字相同。每个跑 5 次，取最短用时和最大峰值内存。环境：Apple M3，macOS，宿主机。重新测量用 `make bench`。

| 基准 | 内容 | 旧 GC (ms) | 计数 (ms) | 旧峰值 (KB) | 新峰值 (KB) |
|---|---|---|---|---|---|
| `trees` | 二叉树，大量短命对象 | 1310 | 570 | 38160 | 10448 |
| `objects` | 对象进出 `vector`、作参数、方法调用 | 310 | 110 | 15968 | 9072 |
| `closures` | 闭包捕获对象 | 220 | 100 | 1552 | 1440 |
| `strings` | 拼接、`split`、比较 | 630 | 400 | 2256 | 1808 |
| `maps` | `map<string, int>`，f-string 键 | 200 | 220 | 6832 | 8992 |
| `cycles` | 双向链表，只能靠环回收 | 650 | 660 | 2000 | 3072 |

- 用时：除 `maps`（慢 10%）和 `cycles`（持平）外，快 1.6～2.8 倍。原因是去掉了根栈、临时根、写屏障和全局锁。
- 峰值内存：短命对象一不用就释放，`trees` 降到四分之一左右。
- `maps` 的内存多出约 30%：每个字符串现在是独立的计数对象，比原来按值存放多了 16 字节头部和 16 字节的 `len`/`cap`。测量过程中发现 f-string 的结果保留了构建时的 48 字节缓冲区；现在起始缓冲区改为 16 字节，超过一半空闲时会收缩，内存从约 10 MB 降到 9 MB。
- `cycles` 是计数最不利的情况：每一个环都要等环回收器处理。
- 未测：延迟分布（计数没有回收停顿，只有环回收器在候选数达到阈值时运行一次）、vOS 上的数字。
