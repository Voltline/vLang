# 10. unsafe 与 C 互操作

## 10.1 unsafe 块

编译器无法检查安全性的操作必须写在 `unsafe { ... }` 块里：

- 裸指针的读写、偏移和转换，`addr_of`，`span.raw_ptr()`；
- 内联汇编 `asm`；
- 捕获不可共享值的 `spawn`（块内跳过可共享检查）。

`unsafe` 块不改变其他规则，类型检查、引用计数照常进行。把 `unsafe` 块保持得尽量小，并在旁边写明为什么它是安全的。

## 10.2 裸指针 `rawptr<T>`

`rawptr<T>` 是一个指向 T 的地址，没有引用计数，也不做边界检查，用于驱动、内存映射和 C 接口。它可以存放在变量、字段和 `struct` 里，但对它的操作都要在 `unsafe` 中进行。

| 写法 | 说明 |
|---|---|
| `addr_of(x)` | 变量、字段、数组或数组元素的地址；只用于值类型，不能对临时值取址 |
| `rawptr<T>(地址)`、`rawptr<U>(p)` | 由整数地址构造，或转换指针类型 |
| `s.raw_ptr()` | 视图首元素的地址 |
| `p.addr() -> u64` | 地址的数值 |
| `p.offset(n)`、`p.add_bytes(n)` | 偏移 n 个元素、n 个字节 |
| `p.read() -> T`、`p.write(v)` | 读写 |
| `p.volatile_read()`、`p.volatile_write(v)` | 不会被优化掉的读写，用于设备寄存器 |
| `p.as_span(n)` | 把从 p 开始的 n 个元素当作 `span<T>` |
| `p.as_span(n, owner)` | 同上，视图持有 owner 对象的引用，可以返回到外面 |

```vlang
struct Pixel {
    let r: u8;
    let g: u8;
    let b: u8;
    let a: u8;
}

func main() {
    let pixels: [4]Pixel;
    let word: u32 = 0;
    unsafe {
        let p = addr_of(pixels[0]);
        p.offset(2).write(Pixel(r: 255, a: 255));
        let bytes = rawptr<u8>(p).as_span(16);
        bytes[1] = 7;
        rawptr<u32>(addr_of(word)).write(0x01020304);
    }
    println(pixels[2].r, pixels[2].a, pixels[0].g, f"{word:x}");
}
```
```text
255 255 7 1020304
```

## 10.3 内联汇编

```vlang ignore
asm("模板");
asm("模板", "约束");
asm("模板", "约束", 实参...);
```

模板和约束使用 LLVM 内联汇编的写法，实参作为输入操作数。`asm` 没有输出操作数和返回值，需要读取寄存器时请通过内存（例如 `addr_of` 得到的指针）传递。必须写在 `unsafe` 块中，内容与目标架构相关，通常配合 `@if (arch == "...")` 使用。

```vlang
func main() {
    unsafe {
        asm("nop");
    }
    println("after nop");
}
```
```text
after nop
```

## 10.4 调用 C 函数

```vlang ignore
extern "C" func 名字(参数...) -> 返回类型;
extern "C" func printf(fmt: string, ...) -> int;           // 可变参数
@link_name("c_symbol") extern "C" func vl_name(x: int);     // vLang 中的名字与链接符号不同
```

- 参数和返回值按 C 的调用约定传递，类型的对应关系见 [ABI v1](../abi.md)：整数和浮点数对应同宽的 C 类型，`struct` 和 `union` 按 C 的布局，`rawptr<T>` 对应 `T*`，`bool` 对应 `_Bool`。
- `string` 作为参数时传递 `const char*`，指向以零结尾的字节，只在调用期间有效。
- 可变参数前至少要有一个固定参数；传给可变参数的值按 C 的规则提升（`f32` 变成 `double`，窄整数变成 `int`）。
- C 函数指针的类型写作 `extern "C" func(A, B) -> R`（没有返回值时写 `-> void`），对应 C 的 `R (*)(A, B)`。参数和返回值只能是整数、浮点、无负载的枚举、`rawptr<T>` 或另一个 `extern "C" func`。它可以用在参数、局部变量、返回值和 `struct` 字段中，可以是 `nil`，在 vLang 中可以直接调用。
- 能转成 `extern "C" func` 的只有：签名相同的顶层函数（包括 `extern "C"` 函数）的名字，以及不捕获外层变量的匿名函数。其他函数值（参数、变量、捕获了变量的匿名函数）是闭包对象，编译时报错。C 回调需要的上下文经 C 的 `void*` 参数传递。
- `extern "C"` 函数的签名里不能直接写 vLang 的函数类型 `func(...)`：那是闭包对象，C 无法当作函数指针调用。
- 要把闭包对象本身交给 C（由 C 按 [ABI v1 第 6 节](../abi.md#6-函数值) 调用），在 `unsafe` 中写 `rawptr<void>(f)`，对应的参数声明为 `rawptr<void>`。指针不持有对象：C 使用它期间，vLang 一侧要让 `f` 保持存活。
- 链接额外的库用命令行的 `-l`、`-L`，见 [12.1](12-tools.md#121-vlangc)。

```vlang
extern "C" func qsort(base: rawptr<void>, n: usize, size: usize,
                      cmp: extern "C" func(rawptr<void>, rawptr<void>) -> i32);

func main() {
    let nums: [4]i32 = [3, 1, 4, 2];
    unsafe {
        qsort(rawptr<void>(nums.span().raw_ptr()), 4, sizeof(i32), func(a: rawptr<void>, b: rawptr<void>) -> i32 {
            unsafe { return rawptr<i32>(a).read() - rawptr<i32>(b).read(); }
        });
    }
    println(nums[0], nums[1], nums[2], nums[3]);
}
```
```text
1 2 3 4
```

```vlang
extern "C" func strlen(s: string) -> usize;
extern "C" func abs(x: int) -> int;
@link_name("labs") extern "C" func long_abs(x: i64) -> i64;

func main() {
    println(strlen("hello"), abs(-3), long_abs(-5000000000));
}
```
```text
5 3 5000000000
```

## 10.5 导出给 C

`export "C" func 名字(...) { ... }` 用不加修饰的 C 符号名导出一个函数，供 C 代码、汇编或链接脚本调用。`@link_name("符号")` 指定导出的符号名，`@section(".text.boot")` 把函数放进指定的段。泛型函数不能导出。

```vlang ignore
@section(".text.boot") @link_name("kernel_entry")
export "C" func entry(hart: u64) { ... }
```

## 10.6 freestanding 与无堆分配

- `--freestanding` 生成不依赖操作系统的代码：只链接最小运行时 `libvlangrt-core.a`，没有 libc、线程和环回收器；不能导入 `os`、`sys`、`net`，不能使用 `spawn`、通道和 `select`；可以没有 `main`，用来生成目标文件或内核模块。字符串、容器和 f 字符串都可以用（浮点数的格式化和 `print` 除外）；`libvlangrt-core.a` 只需要宿主提供 `memcpy`、`memmove`、`memset`、`memcmp`。
- 编进内核时，用 `-emit-ir` 生成 LLVM IR，再由内核自己的编译参数（目标、代码模型、软浮点 ABI 等）编译；core 运行时的源码同样以这些参数编译，没有线程局部存储的环境加上 `-DVLANG_FREESTANDING_NO_TLS`。vOS 的 `/proc/cpuinfo`（`kernel/vl/cpuinfo.vl`）就是这样编进内核的。
- `--no-alloc` 在编译期禁止一切隐式的堆分配：`new`、容器的创建、`vector` 字面量、f 字符串和字符串连接都会报错。
- 宿主程序或内核在第一次分配之前调用 C 接口 `vlang_set_allocator(const VlangAllocator*)`，可以换成自己的分配器（固定大小的池、arena 等）。

## 10.7 由 C 头文件生成绑定

`vlangc bindgen header.h -o bindings.vl` 从 C 头文件中提取整数 `#define`、`enum`、`struct`（包括 `packed` 和定长数组字段）和函数原型，生成对应的 vLang 声明。C 函数指针（`typedef`、字段和参数）生成 `extern "C" func(...) -> R`；可变参数的函数指针，以及参数或返回值不能这样表示的（例如按值传递的 `struct`），生成 `rawptr<void>`。生成的文件可以直接导入，也可以作为手写绑定的起点。
