# vLang ABI v1

> 状态：**已冻结**（2026-12-24）。设计理由见 [memory-model.md](memory-model.md)。
> 本文件是规范：编译器（`src/codegen_utils.cpp`）和运行时（`runtime/vlang_abi.h`）都按这里的数字实现，
> `runtime/tests/abi_layout_test.c` 用 `_Static_assert` 逐项核对。`make runtime-test` 会运行这个测试。

## 1. 适用范围

- 64 位目标：RV64（vOS）、AArch64、x86-64 宿主机。指针和 `size_t` 都是 8 字节，结构按 C 规则对齐。
- ABI v1 覆盖：对象头、类型描述、字符串、`vector` 的载荷、函数值、调用约定、运行时符号和版本检查。
- **不**在 ABI 里：`map`、`deque`、`queue`、`channel` 和 weak 单元的载荷（只通过运行时函数访问）、反射信息的内部布局、名字修饰（目前整个程序是一个 LLVM 模块，函数都是内部链接）。

## 2. 引用与对象头

引用是**载荷的地址**，`nil` 是 `NULL`。载荷前面是 16 字节的头部：

```c
typedef struct VlangHeader {        // 位于 ref - 16
    uint32_t         strong;        // +0  强引用数，原子操作
    uint32_t         flags;         // +4  VLANG_F_*，原子操作
    const VlangType* type;          // +8  即 ref - 8
} VlangHeader;
```

| 标志 | 值 | 含义 |
|---|---|---|
| `VLANG_F_IMMORTAL` | `0x01` | 静态对象，或计数已饱和：retain/release 什么都不做 |
| `VLANG_F_WEAK` | `0x02` | 有 weak 单元指向它 |
| `VLANG_F_BUFFERED` | `0x04` | 在环回收器的候选缓冲区里 |
| `VLANG_F_DROPPED` | `0x08` | drop 已运行 |
| `VLANG_F_COLOR` | `0x30` | 环回收器的颜色（内部） |
| `VLANG_F_SHARED` | `0x40` | 预留 |

其余位预留，必须为 0。

- 计数达到 `0xFFFFFFFF` 时饱和，对象变为永生，不会回绕。
- 析构结束后计数不为 0（`this` 在析构中逃逸）会 panic。
- 静态对象（字符串字面量、函数值）的头部是 `{1, IMMORTAL, type}`，载荷紧跟在后面，16 字节对齐。

## 3. 类型描述 `VlangType`（112 字节）

| 偏移 | 字段 | 说明 |
|---|---|---|
| 0 | `uint32_t abi_version` | 等于 1 |
| 4 | `uint32_t kind` | 见下表 |
| 8 | `uint64_t size` | 值的大小；0 表示变长（字符串、缓冲区） |
| 16 | `uint64_t align` | |
| 24 | `drop(value)` | 释放值持有的东西；`NULL` 表示无事可做 |
| 32 | `copy(dst, src)` | 复制并取得新引用；`NULL` 表示 `memcpy` |
| 40 | `trace(value, visit, ctx)` | 对每个可能成环的引用调用 `visit`；`NULL` 表示不会成环 |
| 48 | `const char* name` | |
| 56 | `const void* reflect` | 类的反射信息，否则 `NULL` |
| 64 | `void* const* methods` | 虚函数表，第 i 项是第 i 个方法；否则 `NULL` |
| 72 | `const VlangType* base` | 基类的描述，否则 `NULL` |
| 80 | `const VlangInterfaceEntry* interfaces` | 类实现的接口表（Phase 6 增量），否则 `NULL` |
| 88 | `void* reserved[3]` | 必须为 0 |

接口表是 `VlangInterfaceEntry { const void* iface; void* const* methods; }`（16 字节）的数组，以 `iface == NULL` 的一项结尾。
`iface` 是接口的标识，只比较地址；`methods` 的第 i 项是接口第 i 个方法（按声明顺序）在这个类上的实现，第一个参数是对象引用。
表里包含类自己声明的接口和从基类继承的接口；子类重写的方法放的是子类的实现。
接口值与类引用的表示相同（一个对象引用），调用方用 `vlang_interface_methods(type, iface)` 取得方法表。
这一项占用的是原先的 `reserved[0]`：旧的描述里它为 0，读作“没有实现任何接口”，所以 ABI 版本仍是 1。

同一个结构既描述堆上的载荷，也描述字段或容器里的一个槽位。

| kind | 值 | kind | 值 |
|---|---|---|---|
| `PLAIN` | 0 | `VECTOR` | 6 |
| `REF` | 1 | `MAP` | 7 |
| `STRING` | 2 | `DEQUE` | 8 |
| `OBJECT` | 3 | `QUEUE` | 9 |
| `CLOSURE` | 4 | `CHANNEL` | 10 |
| `BUFFER` | 5 | `WEAK` | 11 |
| | | `VALUE` | 12 |
| | | `SYNC` | 13 |

运行时导出的槽位描述：

| 符号 | 槽位里存的东西 |
|---|---|
| `vlang_type_plain1`/`2`/`4`/`8` | 1、2、4、8 字节的标量 |
| `vlang_type_ref` | 可能成环的引用 |
| `vlang_type_ref_acyclic` | 不会成环的引用 |
| `vlang_type_string_ref` | 字符串引用 |

其他大小的标量聚合和含引用的元组，由编译器生成描述：`__vlang_plain.N`，以及 `__vlang_valtype.*`（kind 为 `VALUE`）。

## 4. 各类值的表示

| vLang 类型 | 表示 | 大小 |
|---|---|---|
| `int`、`i64`、`byte`、`bool`、`float` 等标量 | 同 C | — |
| `string` | 引用，载荷 `{u64 len; u64 cap; char data[cap+1]}`，以 `\0` 结尾；`NULL` 等同 `""` | 8 |
| `class` | 引用；载荷是基类字段在前、本类字段在后，按 C 规则排列；不含 vtable 指针 | 8 |
| `weak T` | 引用，指向 weak 单元（布局不公开）；`NULL` 表示空 | 8 |
| `func(...) -> R` | 引用，指向函数值对象（第 6 节） | 8 |
| `extern "C" func(...) -> R` | C 函数指针，不计数；窄整数参数和返回值按 C 约定扩展 | 8 |
| `vector<T>` | 引用，载荷布局冻结（第 5 节） | 8 |
| `map`、`deque`、`queue`、`channel` | 引用，载荷不公开 | 8 |
| `atomic<T>` | 引用（kind = `SYNC`），载荷是 8 字节、按 8 对齐的整数槽位，`T` 放在低地址；编译器直接对它发出原子指令（`bool` 按 1 字节） | 8 |
| `mutex<T>`、`rwlock<T>`、`condvar`、`once`、`cancel_token` | 引用（kind = `SYNC`），载荷不公开，只通过 `vlang_mutex_*` 等运行时函数访问 | 8 |
| `error` | 引用（`error` 类的对象），成功时是 `NULL` | 8 |
| 多返回值、元组 `(A, B)` | C 结构体 `{A; B;}`，按值传递和返回 | — |
| `struct`、`union`、定长数组 `[N]T` | 按 C 规则布局的值类型；含受管字段时生成 `VALUE`（kind = 12）类型描述 | — |
| 无负载 `enum` | 底层整数类型（默认 `i32`） | 同底层整数 |
| 带负载 `enum` | `{ u32 tag; payload }`，负载按最大对齐排列；含受管字段时生成 `VALUE` 类型描述 | — |
| `span<T>` / `span<readonly T>` | `VlangSpan { void* ptr; uint64_t len; void* owner; }`，仅作参数与局部变量 | 24 |

### 字符串

- 字面量是永生的静态对象，载荷在头部之后的 +16 处。
- 字符串数据位于 `ref + 16`。传给 C 函数时，编译器传 `ref + 16`；`ref` 为 `NULL` 时传 `""`。
- 运行时只在持有唯一引用时原地修改（`vlang_string_append`），否则复制。

## 5. `vector` 的载荷

```c
typedef struct VlangVector {   // 32 字节
    const VlangType* elem;     // +0  元素的槽位描述
    void*            buf;      // +8  VlangBuffer 的引用；容量为 0 时为 NULL
    uint64_t         len;      // +16
    uint64_t         cap;      // +24
} VlangVector;

typedef struct VlangBuffer {   // 头部之后 32 字节，然后是元素
    const VlangType* elem;     // +0
    uint64_t         len;      // +8  已初始化的元素数，随缓冲区一起 drop
    uint64_t         cap;      // +16
    uint64_t         reserved; // +24
    char             data[];   // +32
} VlangBuffer;
```

缓冲区本身是计数对象，供 `span<T>` 共享。`vector` 通过 `get`/`set` 直接写入共享缓冲区，仅在扩容、缩小或 `clear` 且引用数 > 1 时更换缓冲区，避免破坏活跃 `span` 看到的元素。

## 6. 函数值

函数值是一个 `CLOSURE` 对象，载荷的第一个字段是代码地址，后面是按值捕获的变量：

```c
struct { void* code; /* 捕获的变量 */ };
```

- 调用 `f(a, b)` 就是 `code(f, a, b)`：对象本身作为第一个参数传入。
- 普通函数取值（`let f = add;`）得到一个静态的永生对象，代码地址指向一个忽略第一个参数的转接函数。
- 函数值不能出现在 `extern "C"` 签名里。C 函数指针是另一个类型 `extern "C" func(...) -> R`，只能由顶层函数的名字或不捕获变量的匿名函数得到，值是代码本身的地址。闭包对象要在 `unsafe` 中写成 `rawptr<void>(f)`，传给 `rawptr<void>` 参数，C 一侧按上面的方式调用 `code(f, ...)`。这个指针是借用的，不增加计数。
- 和 [memory-model.md](memory-model.md) 草案里的 `{fn, env}`（16 字节）不同：v1 采用单个对象。函数值和其他引用一样是 8 字节，计数和 weak 不需要特殊处理。

## 7. 调用约定

- 使用目标平台的 C 调用约定。
- **引用参数是借用的**：调用期间由调用方保证对象存活，被调方不释放；要存起来就自己 retain。
- **返回的引用带一个计数（+1）**，由调用方接管。
- 运行时的容器接口也按借用传入元素；`push`、`set`、`insert` 复制槽位并取得新引用，`pop` 把槽位里的引用交给调用方。编译器向容器插入临时值时会把引用直接移交过去。
- panic：打印信息，调用 `vlang_panic_handler`（可以替换），然后 `abort`。不展开栈，`defer` 不会运行。

## 8. 运行时与版本

- **`libvlangrt-core.a`**：`vlang_rc.c`、`vlang_string.c`、`vlang_vector.c`、`vlang_deque.c`、`vlang_map.c`。包括计数、weak、字符串、容器、panic 和分配器接口。
- **`libvlangrt.a`**：core 加上 hosted 部分，即环回收器、格式化、线程和 `spawn`、`channel`、同步类型与计时器（`vlang_sync.c`）、`os`、`net`。
  `mutex<T>` 与 `rwlock<T>` 保护的值放在单独的块里，用创建时传入的 `VlangType` 释放和追踪；`vlang_mutex_value` / `vlang_rwlock_value` 在调用线程没有持锁时 panic。
  `std.after` 和 `cancel_after` 的计时器在一个后台线程上触发；未触发的计时器算作活动任务，环回收器在它们触发之前不会运行，`vlang_runtime_shutdown` 会丢弃仍未触发的计时器。
- 分配器接口：`vlang_set_allocator(&(VlangAllocator){alloc, free, ctx})`，只能在第一次分配之前调用。
- 版本检查：
  - 运行时导出 `const int __vlang_abi_v1`，每个编译出的程序在 `main` 里引用它，链接到不匹配的运行时会直接失败。
  - 每个 `VlangType` 的 `abi_version` 都是 1。
- 程序入口：`main` 先调用 `vlang_runtime_init()`，结束时调用 `vlang_runtime_shutdown()`（做最后一次环回收）。
  环境变量 `VLANG_LEAK_CHECK=1` 会让退出时仍存活的对象数打印到 stderr。

## 9. 兼容规则

冻结之后，v1 只允许：

- 增加运行时函数；
- 增加 `kind` 和 `flags` 的取值；
- 使用 `reserved` 字段，旧值 0 必须保持原来的含义。

改动已有字段的偏移、大小或含义，需要 ABI v2：符号改为 `__vlang_abi_v2`，`abi_version` 改为 2。
