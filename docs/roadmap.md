# vLang 路线图

> **定位**：vLang 是 vOS 的第一方开发语言。它先承担 vOS 的用户态工具和系统服务，再逐步替换部分系统组件，并为 Vitra（Phase 21 的 3D 图形引擎）和图形服务（vOS Phase 20）提供开发语言。
>
> **本版取代** Gemini 草拟的《vLang 系统开发语言演进路线图》。差异主要在三点：
> 1. **内存模型重做**，并且放在所有后续阶段之前。
> 2. **ABI 一次定稳**。这次之前，ABI 和语法都可以改；ABI v1 冻结之后，只做增量扩展。
> 3. **目标明确**：所有功能都按"vOS 系统组件能用、Vitra 能用"来取舍。

## 一、原则

1. **不为兼容旧设计绕路**。vLang 还没有大规模使用，现在改造的代价最小。旧写法如果不合新模型，就直接改掉，由 `vlangc` 给出带 Fix-It 的诊断，并把仓库里和 vOS 里现有的 `.vl` 代码一并迁移。
2. **ABI v1 冻结之后保持稳定**。冻结的范围是：
   - 对象头、类型描述、字符串、切片、容器、闭包的内存表示；
   - 调用约定和名字修饰；
   - 运行时符号。

   之后只允许增加新符号、新类型和类型描述里预留的字段。
3. **一种显而易见的写法**。同一件事只留一种主写法，延续现在的 `print`/`println` 风格。
4. **确定性优先**。资源和内存的释放时机要能预测。系统服务、图形帧循环和以后的内核代码都不能接受不可预测的停顿。
5. **每个阶段都能单独交付**。语法改动先出方案并附示例代码，确认后再实现；每个阶段都要带回归测试，并在 vOS 上通过 smoke 测试。

## 二、现状（2026-12-24）

**已完成**
- 基础语言：类、继承、闭包、`spawn`/`channel`/`select`、模块、`os`/`net` 模块、f-string。
- Phase 1（Gemini，提交 749c6cd）：
  - 完整的标量类型。`int` 就是 `i32`，现在只是把它和 `i64` 等分开了，不是语义变化。
  - `const`/`readonly`。
  - `@if` 条件编译。
  - 容器 API、Clang 风格的诊断、`vlangc` 驱动。
- Phase 2：统一的引用计数、`weak`、环回收器，ABI v1 冻结（见第四节）。
- Phase 3、4：值类型（`struct`/`union`、带负载 `enum` 与 `match`、`span<T>`）、`unsafe`、FFI、freestanding。
- Phase 5：`atomic<T>`、`mutex<T>`、`rwlock<T>`、`condvar`、`once`、`cancel_token`、`std.after`，`readonly` 字段，`spawn` 的可共享检查。
- Phase 7：DWARF、`pub`、增量编译、`vlangc test`、`vlangfmt`、LSP。Phase 9：完整的语言参考文档（[docs/reference](reference/README.md)）。
- Phase 6：泛型函数、泛型 `class`/`struct`、`interface` 与 `implements`、泛型约束、接口值的动态分发、运算符重载，容器名不再是关键字。顺带：省略返回类型现在表示不返回值（原先默认 `int`，旧代码用 `tools/migrate_return_types.py` 迁移）。下面"三套规则"一段描述的是 Phase 2 之前的状态，保留作为背景。
- 2026-12-27（为 vOS 的 Visor 界面框架）：参数默认值（编译期常量，在调用处按字面量代入）、具名实参（位置实参之后，按声明顺序）、尾随闭包（最后一个函数参数），见 [5.1](reference/05-functions.md#默认值具名实参与尾随闭包)。

**Phase 2 之前，内存模型有三套规则**

| 类别 | 现状 | 问题 |
|---|---|---|
| `string` | 值语义，每次赋值、传参、存入容器都深拷贝 | 开销 O(n)，无法零拷贝 |
| 容器、`channel` | 原子引用计数，按引用共享 | 和字符串的语义相反；被对象字段持有时，靠 `heap_refs` 与 GC 协作 |
| `new` 对象 | 增量三色标记-清除 GC | 见下 |

GC 存在以下结构性问题：
- 每次 `new` 和每次写屏障都要拿全局锁；每个指针型局部变量进出作用域，都要给本线程的根栈加锁、解锁。多线程无法扩展。
- 只认指向对象开头的指针，切片和指向对象内部的指针无法让对象保持存活。
- 容器元素只认 PLAIN/STRING/GCPTR/CONTAINER 四类，写死在运行时。因此有"含字符串或指针的 class 必须存成 `*T`"的限制，用户泛型也无从实现。
- `delete` 之后，其他别名仍能访问已经析构的对象。
- 析构函数在 GC 锁里运行，回收时机不确定，不适合系统服务和帧循环。

## 三、阶段总览

```mermaid
flowchart LR
    P1["Phase 1 (done)\nScalars / const / @if"]
    P2["Phase 2\nMemory model and ABI v1"]
    P3["Phase 3\nValue types and views\nstruct, slices, enum+match"]
    P4["Phase 4\nUnsafe, FFI, freestanding"]
    P5["Phase 5\nConcurrency"]
    P6["Phase 6\nGenerics and interfaces"]
    P7["Phase 7\nTooling and modules"]
    P8["Phase 8\nvOS adoption"]
    P9["Phase 9\nLanguage reference"]
    P1 --> P2 --> P3 --> P4
    P3 --> P5
    P3 --> P6
    P4 --> P8
    P5 --> P8
    P6 --> P8
    P6 --> P7
    P8 --> P9
    P7 --> P9
```

| 阶段 | 内容 | ABI |
|---|---|---|
| Phase 2 | 统一的引用计数模型、类型描述、运行时重写、**ABI v1 冻结** | 一次性重定义，然后冻结 |
| Phase 3 | `struct`、切片、带负载的 `enum` 与 `match`、布局控制 | 在 v1 内定义（Phase 2 就预先确定它们的表示） |
| Phase 4 | `unsafe` 与裸指针、C FFI、freestanding 配置、分配器 | 增量 |
| Phase 5 | 原子类型、锁、可共享类型规则、取消 | 增量 |
| Phase 6 | 用户泛型（单态化）、`interface`、运算符重载（已完成） | 增量：类型描述多了接口表 |
| Phase 7 | DWARF、`pub`、增量编译、`vlangc test`、`vlangfmt`、LSP（已完成） | 模块元数据格式单独版本化（`vlm` 第 1 版） |
| Phase 8 | 在 vOS 上推广：工具、系统服务、图形服务、Vitra | 只用不改 |
| Phase 9 | 完整的语言参考文档（已完成） | — |

Vitra 和系统组件需要的能力分散在各个阶段里，第六节专门列出。

## 四、Phase 2：内存模型与 ABI v1（已完成，2026-12-24）

### 4.1 模型：一种所有权规则

- **值类型**：标量、`enum`，以及 Phase 3 的 `struct` 和切片。赋值就是复制；如果里面含有受管字段，就由编译器生成的复制和销毁代码处理。
- **引用类型**：`string`、容器、`channel`、`class` 对象、闭包。它们共用一种对象头，用**引用计数**管理。最后一个引用消失时，立即析构并释放。
  - `string`：不可变的共享缓冲区，赋值只增加计数。修改操作返回新字符串；如果当前持有者是唯一引用，就原地修改，即写时复制。
  - 容器：共享语义保持不变，并入统一的对象头。
  - `class`：一律是堆上的引用类型。按值使用、需要固定布局的数据交给 Phase 3 的 `struct`。
- **弱引用**：引入 `weak` 引用来打破环，用于父子指针、观察者、缓存等。
- **环回收器**：可选。采用 trial deletion（同步环回收）算法，只扫描可疑的根，不需要影子根栈和写屏障。
  - hosted 程序默认开启；
  - freestanding 配置（Phase 4）关闭，有环就算泄漏，由编译器和测试负责发现。
  - 类型描述从第一天起就带追踪函数，所以开关回收器不影响 ABI。
- **`delete`**：语义改为"释放这个变量持有的引用并置 `nil`"，不再强制析构仍被别人引用的对象。是否保留这个关键字，或换成 `drop(x)`，在方案里定。
- **移动和省略**：编译器在变量最后一次使用时把它移走，不做计数增减；参数按借用传递，返回值带一个引用。这些都是优化，不改变 ABI。
- **跨线程**：计数用原子操作。RISC-V 和 AArch64 的原子加都很便宜，先保证正确和 ABI 稳定。以后如果改成"对象未共享时用非原子计数"，只需用对象头里的预留位，ABI 不变。

### 4.2 ABI v1 要冻结的内容

| 项目 | 初步设计（以方案评审为准） |
|---|---|
| 对象头 | `{ refcount: u32 或 u64（原子）, flags: u32（共享、环回收标记、弱引用存在等，含预留位）, type: *TypeInfo }` |
| `TypeInfo` | `{ abi_version, size, align, drop, trace, clone_for_cow, name, reflect: *ReflectInfo, vtable, 预留字段 }` |
| `string` | 指向 `{ 对象头, len: usize, cap: usize, bytes[] }` 的单个指针，以 `\0` 结尾，方便直接传给 C |
| 切片 `[]T` | `{ ptr: *T, len: usize }`，16 字节，按值在寄存器里传递。是否带一个指向所有者的引用（变成 24 字节），在方案里定 |
| 容器 | 统一对象头，加上各自的布局。元素的复制、销毁、追踪全部通过元素的 `TypeInfo` 完成，不再写死四类元素 |
| 闭包 | `{ fn: *code, env: *对象 }`，环境对象由引用计数管理 |
| `class` | 对象头 + vtable 指针 + 字段（按 C 规则对齐）；反射信息从 `TypeInfo` 取 |
| 可失败结果 | 现有的 `error` 加多返回值保持不变，表示方式一并写入 ABI |
| 调用约定 | 目标平台的 C 调用约定。受管参数按借用传递（被调方不释放），返回值带一个引用 |
| 名字修饰 | `vl_<模块>_<名字>` 加类型后缀，泛型实例的修饰规则在这里预先定好 |
| panic | 不展开栈：打印信息，再调用可替换的 `vlang_panic_handler`，然后中止进程。`defer` 只在正常返回时运行 |
| 运行时分层 | `libvlangrt-core`（对象、计数、字符串、容器、panic，只依赖分配器接口，不依赖 libc）和 `libvlangrt-hosted`（os、net、线程、环回收器） |
| 版本 | 导出 `__vlang_abi_v1` 符号；模块元数据和 `TypeInfo` 里都带 ABI 版本号 |

### 4.3 步骤

> 完成情况：设计见 [memory-model.md](memory-model.md)，规范见 [abi.md](abi.md)，性能对照见 memory-model.md 第十一节。
> 2027-01-02 补完：局部变量在最后一次使用时移动，vOS 上的性能数字和延迟分布，见 memory-model.md 第十二节。

1. **方案**：写一份带示例代码的设计文档，覆盖以下几点，评审通过后才动代码。
   - 语法上的变化：`class` 一律是引用类型、`*T` 的去留、`weak`、`delete`；
   - 4.2 里的每个表示；
   - 迁移规则。
2. **ABI 规范**：`docs/abi.md`，冻结时以它为准。另外为每个布局写 C 端的布局测试（`sizeof`/`offsetof` 对照）。
3. **新运行时 core**：对象头、`TypeInfo`、计数、字符串、容器，与旧运行时并存，用单元测试验证。
4. **编译器**：
   - 为每个类型生成 `TypeInfo` 以及复制、销毁、追踪函数；
   - 生成计数代码，在最后一次使用时做移动；
   - 去掉影子根栈、临时根、写屏障和对象钉住。
5. **环回收器和弱引用**，含多线程测试。
6. **迁移**：vLang 测试、`bench`，以及 vOS 上的 `.vl` 程序（ls、cat、head、tail 等）和 vOS smoke 测试。
7. **性能对照**：在宿主机和 vOS 上，对照旧 GC 测吞吐、内存峰值和延迟分布，数字写进文档。
8. **冻结 ABI v1**：删除旧 GC 运行时。

## 五、Phase 3 到 Phase 9

### Phase 3：值类型与视图（已完成）
> 方案：[value-types.md](value-types.md)（已完成）。

- `struct`：值语义，按 C 布局，可以含受管字段（由编译器生成复制和销毁），支持 `@packed`、`@align(N)`。另有 `union`。
- `sizeof`、`alignof`、`offsetof`，都是 `const usize`。
- 视图 `span<T>` 和 `span<readonly T>`：
  - `v.span(pos, count)`，带边界检查；
  - 可以从 `vector`、定长数组、`string`（只读，`s.bytes()`）零拷贝构造；
  - 只能作参数和局部变量；`for x in s`。
- 带负载的 `enum` 和 `match`：解构绑定、穷举检查。`Option` 和 `Result` 风格的错误处理，在方案里评估是否引入。
- 无负载的 `enum` 保持整数表示。

### Phase 4：底层能力、FFI 与 freestanding（已完成）
- `unsafe { }` 块、`rawptr<T>` 裸指针（`.addr()`、`.offset(n)`、`.add_bytes(n)`、`.read()`/`.write(v)`、`.volatile_read()`/`.volatile_write(v)`、`.as_span(len)`、`.as_span(len, owner)`、`span.raw_ptr()`）与内联汇编 `asm("template", "constraints", args...)`。
- C FFI 增强：`export "C"` 导出未修饰 C 符号、`extern "C" func f(..., ...)` 可变参数、vLang 顶层函数作为 C 回调、`@section("...")` 与 `@link_name("...")` 属性。
- `vlangc bindgen <header.h> [-o out.vl]` C 头文件绑定生成工具（`tools/vlang_bindgen.py`）。
- `--freestanding` 与 `--no-alloc` 编译模式（独立链接 `libvlangrt-core.a`、无 libc/线程依赖、自定义 `VlangAllocator` 注入与编译期零堆分配校验）。

### Phase 5：并发（已完成，2026-12-24）
- `atomic<T>`（整数和 `bool`），可选的 `memory_order.relaxed/acquire/release/acq_rel/seq_cst`，默认 `seq_cst`，编译为 LLVM 原子指令。
- `mutex<T>`、`rwlock<T>`、`condvar`、`once`，与容器一样是声明即创建的引用类型，配合 `defer` 使用。受保护的值只能在持锁时用 `get()`/`set()` 访问；锁不可重入，误用（重复加锁、未持锁解锁或访问）在运行时 panic，而不是死锁或竞争。
- `class`/`struct` 字段可以声明为 `readonly`，只能在构造时赋值。
- 可共享类型规则：`spawn` 只能捕获可共享的值，编译期检查，`unsafe { }` 中跳过。可共享的是标量、枚举、字符串、`channel`、同步类型，以及由它们组成的数组、struct 和元组；对象要求它的类和所有子类的字段都是 `readonly` 且可共享。容器和函数值不可共享。
- `channel` 用来移交数据：发送的值交给接收方，元素类型不必可共享（“生产者创建对象、发送、不再使用”）；发送之后不再修改它。
- 取消与超时：`cancel_token`（`cancel`、`cancelled`、`cancel_after`、`done()` 返回取消时关闭的 channel）和 `std.after(ms)`；`select` 增加了不绑定变量的接收分支 `case ch.recv() { }`。
- 尚未做：M:N 调度（不影响 ABI）；全局变量不在可共享检查的范围内。

### Phase 6：泛型与接口（已完成，2026-12-24）
- 泛型函数和泛型 `struct`/`class`，编译期单态化。名字修饰规则在 Phase 2 已经定好。
- `interface`：既可以做泛型约束（`<T: Shape>`），也可以做动态分发。类和 struct 用 `implements` 显式声明实现哪些接口。
  接口值就是对象引用本身，不是 `{ 数据, vtable }` 胖指针：每个类的类型描述在原先保留的槽位里多了一张接口表，调用时按接口查到方法表再按下标调用（ABI 增量，见 `docs/abi.md`）。这样接口值和类引用的表示相同，赋值、容器、`weak` 都不用改。struct 是值类型，只能用于泛型约束，不能直接当作接口值。
- 去掉词法层写死的 `vector`/`map` 等关键字：内建容器和同步类型的名字只在后面跟着类型实参（`vector<int>`）时是类型，其他场合是普通名字，可以用作变量、字段、方法和函数名；用户类型同名时优先（`mutex`、`condvar` 这类不带参数的名字）。
  和最初的设想不同，容器的实现仍留在 C 运行时里，没有改写成 vLang 泛型：内存表示本来就冻结在 ABI v1，改写不会带来新能力，反而要让每个程序多编译一份容器代码。以后泛型类若要直接复用这些容器的实现，再考虑。
- 运算符重载（为数学类型准备）：只开放算术运算（`+ - * / %`、取负）和下标（`[]`、`[]=`），写作 `operator +(o: Vec3) -> Vec3 { ... }`。同一运算符可以按参数类型重载；左侧必须是定义它的类型；`a op= b` 由 `operator op` 得到。比较、逻辑、位运算不能重载。

### Phase 7：工具链与模块（已完成，2026-12-25）
- DWARF 调试信息（`-g`），可以在 vOS 上用 gdb 调试 vLang 程序。（已完成，2026-12-25：函数、行号、参数与局部变量，类型按 ABI 描述；在 vOS riscv64 上用 gdb 验证过断点、回溯、`finish`、`info locals`。）
- `pub` 可见性，`import` 采用包路径。（已完成，2026-12-25：顶层声明默认只在本模块可见，写 `pub` 才能被导入方使用，类成员不受影响；过渡期内违反是警告，下一轮改为错误。模块按完整路径区分，`import a.b as c;` 解决末段同名，搜索路径加上 `VLANG_PATH` 与 `<prefix>/lib/vlang`。没有引入包清单。）
- 模块接口元数据和增量编译。（已完成，2026-12-25：前端仍读取整个程序；codegen 之后按源文件拆分 LLVM 模块，函数只在所属文件的模块里定义，共用的辅助代码各模块各有一份，类型描述与接口标识用 linkonce_odr 合并；以拆分后模块的 IR 加后端命令为键缓存目标文件，因此复用的结果与重新编译完全相同。接口元数据为 JSON（`vlm` 第 1 版，带 ABI 版本），由 `-emit-interface` 输出；vOS 经 `-emit-ir` 构建，不受影响。）
- `vlangc test`、`vlangfmt`、LSP，后者复用现有的诊断引擎。（`vlangc test` 已完成，2026-12-25：测试是 `*_test.vl` 中的 `func test_名字() -> error`，每个测试单独一个进程，支持 `-run`、`-v`、`-timeout`；内置 `testing` 模块提供检查函数。`vlangfmt` 已完成，2026-12-25：基于词法单元，保留换行与注释，只统一缩进、空格与空行，不折行；输出重新分词后必须与输入一致。LSP 已完成，2026-12-25：`vlangc lsp`，诊断、悬停、跳转到定义、文档符号、补全；每次分析 fork 一个子进程运行完整前端（含不调用后端的代码生成，诊断与编译完全一致），不需要重置前端的全局状态，前端崩溃也不影响服务器。）

### Phase 8：在 vOS 上推广
- 用 vLang 重写和新增 vOS 用户态工具，替换一部分 BusyBox 工具。
- 系统服务：init 的一部分、登录相关服务、日志等，按 freestanding 和 hosted 两种配置评估。
- vOS Phase 20 的窗口服务器用 vLang 写。
- Vitra 的上层 API 和示例用 vLang 写。
- 视 freestanding 配置的成熟程度，评估用 vLang 写内核里不在关键路径上的模块（例如某个驱动或文件系统）。（已完成，2027-01-02：vOS 的 `/proc/cpuinfo` 改由 `kernel/vl/cpuinfo.vl` 生成，在 RISC-V 和 AArch64 上输出与原来的 C 代码逐字相同。做法：`vlangc --freestanding --target <内核的三元组> -emit-ir`，再由 clang 以内核的目标参数编译；core 运行时以内核的参数、`-DVLANG_FREESTANDING_NO_TLS` 编译，分配器接到内核堆，panic 接到内核的 PANIC。为此把 f 字符串的格式化缓冲区从 hosted 挪进了 core，core 除 `memcpy`、`memmove`、`memset`、`memcmp` 外不再引用任何符号；内核补上了 `memmove` 和 `memcmp`。结论：freestanding 已经够写内核里不在关键路径上的代码。还不够的地方：浮点数的格式化仍在 hosted，而 RISC-V 内核是软浮点 ABI，内核代码不能用浮点；`std` 的按线程计数器在没有 TLS 时是全局的一份。）

### Phase 9：完整的语言参考文档（已完成，2026-12-25）
> 结果：[docs/reference](reference/README.md)，共 14 章；README 只保留概览。文档里的每个 `vlang` 代码块都由 `tools/doctest.py` 编译运行并核对输出，章节之间的链接也一并检查，作为 `test.sh` 的一项。写文档时对照编译器修正了三处与设计不符的行为：`readonly` 的值类型变量可以修改字段、`const` 字符串可以用数字初始化、`.span()` 只传一个参数能通过检查。Phase 8 等 vOS 稳定后再做，因此 Phase 9 提前完成。

原计划在 Phase 8 之后、语言稳定时写一份完整的 vLang 语言文档。内容包括：
- 词法、类型、表达式、语句、模块；
- 内存模型和并发模型；
- FFI 与 ABI（链接 `docs/abi.md`）；
- 标准库参考；
- 从旧写法迁移的指南。

README 只保留概览。

## 六、为 Vitra 和系统组件准备的能力

| 需求 | 所在阶段 |
|---|---|
| 没有 GC 停顿、析构时机确定（帧循环、驱动） | Phase 2 |
| `f32` 运算，`-ffast-math` 式的选项 | Phase 1 已完成；选项放在 Phase 7 |
| SIMD 向量类型（`simd<T, N>`，映射到 LLVM 向量）和数据并行（`std.parallel_*`） | 已完成，见 [2.9](reference/02-types.md#29-向量-simdt-n) 与 [9.6](reference/09-concurrency.md#96-数据并行) |
| 可替换的执行器（`job`、`Executor`、`spawn(on:, qos:)`、`std.set_default_executor`）、工作窃取的线程池、`task<T>` 与 `task_group<T>` | 已完成，见 [9.8](reference/09-concurrency.md#98-执行器) 与 [9.9](reference/09-concurrency.md#99-有结果的任务taskt-与-task_groupt)；`async func` 与 `await` 见 [9.10](reference/09-concurrency.md#910-async-与-await) |
| `@target_feature` 与 `cpu.has`，可伸缩向量 `simd<T>`（RISC-V V、AArch64 SVE） | 已完成，见 [2.9.1](reference/02-types.md#291-按-cpu-扩展编译target_feature-与-cpuhas) 与 [2.9.2](reference/02-types.md#292-可伸缩向量-simdt)；`for (i, m) in simd<T>.steps(n)`（RVV 上用 vl）、`@dispatch`、`arch.neon` 与 `arch.rvv` 见 2.9.2 与 2.9.3 |
| 精确的布局控制（顶点格式、uniform 块的 std140/std430 对齐） | Phase 3 |
| `[]struct` 零拷贝地映射显存或共享内存（`mmap` → 切片） | Phase 3 + Phase 4 |
| 与 virtio-gpu、ioctl、C 图形接口互操作 | Phase 4 |
| arena 或帧分配器 | Phase 4 |
| 数学库：`vec2/3/4`、`mat4`、四元数，含运算符 | Phase 6 |
| 多线程渲染和资源加载（原子类型、锁、可共享类型规则） | Phase 5 |
| 不依赖 libc 的运行时（系统组件、内核模块） | Phase 2 分层，Phase 4 完成 |
| 源码级调试 | Phase 7 |

## 七、协作方式

- **Phase 2 由一方主导**，覆盖设计和运行时核心，避免内存表示被两方各改一半。另一方负责评审方案、迁移测试和 vOS 上的 `.vl` 代码，以及做性能对照。
- **ABI v1 冻结后**，各线可以并行，划分沿用原草案：
  - 前端和语义线：切片、`enum`/`match`、`pub`；
  - 底层和 ABI 线：`struct`、FFI、`unsafe`、freestanding；
  - 运行时和后端线：并发原语、DWARF。
- 所有语法改动先出方案并附示例代码，由你确认后再实现。
