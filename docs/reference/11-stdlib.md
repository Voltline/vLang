# 11. 标准库

标准库由三部分组成：不需要导入的全局函数、内置类型的方法，以及用 `import` 引入的内置模块 `std`、`os`、`sys`、`net`、`tls`、`http`、`testing`。

本章的签名使用 vLang 的写法。`int` 是 32 位有符号整数，`float` 是 32 位浮点数。“零值”指该类型的默认值：数字为 0，`bool` 为 `false`，字符串为 `""`，对象引用为 `nil`。

## 11.1 全局函数

### 输出与输入

| 签名 | 说明 |
|---|---|
| `print(值...)` | 把参数用一个空格连接后写到标准输出 |
| `println(值...)` | 同 `print`，末尾加换行 |
| `eprint(值...)`、`eprintln(值...)` | 同上，写到标准错误 |
| `readln() -> string` | 读一行，去掉末尾的 `\n`；到文件末尾时返回 `""` |
| `readln() -> (string, bool)` | 解构成两个值时，第二个值在文件末尾为 `false` |
| `parse_int(s: string) -> (i64, error)` | 十进制整数，允许正负号和首尾空白；非法或溢出时返回 `0` 和 error |

可以打印的值：整数、`bool`（`true`/`false`）、浮点数（默认保留 6 位小数）、枚举（打印数值）、字符串、裸指针（`0x...` 或 `nil`）和 `error`（打印消息，空值打印 `nil`）。其他类型请先用 f 字符串转换。一次调用的输出整体写出，多个线程同时打印时不会交错。

```vlang
func main() {
    println("sum", 1 + 2, true, 1.5);
    let n, err = parse_int(" 42 ");
    println(n, err);
    let bad, why = parse_int("4x2");
    println(bad, why);
}
```
```text
sum 3 true 1.500000
42 nil
0 invalid integer: 4x2
```

`print`、`println`、`eprint`、`eprintln`、`readln`、`parse_int` 是保留名字，不能重新定义。vLang 没有全局的 `exit`、`panic`、`len`、`assert`：退出进程用 `os.exit`，长度用 `.len()` 方法，测试中的检查用 `testing` 模块。

### `error`

```vlang ignore
class error {
    let text: readonly string;
    error(text: string);
    func message() -> string;   // 返回 text
    func kind() -> int;         // 默认为 0；子类可以覆盖
}
```

`error("...")` 不写 `new` 也可以创建。`error` 可以被继承（例如 `os.Error`），错误处理的写法见 [5.3 error 与 try](05-functions.md#53-error-与-try)。

### 内存统计与环回收

这些函数控制引用计数之外的环回收器（见 [8. 内存模型](08-memory.md)），不需要导入：

| 签名 | 说明 |
|---|---|
| `live_objects() -> int`、`live_bytes() -> int` | 当前存活的对象数与字节数 |
| `total_allocs() -> int`、`total_freed() -> int` | 累计分配、释放的对象数 |
| `total_collections() -> int` | 环回收运行的次数 |
| `cycle_threshold() -> int`、`set_cycle_threshold(n: i64)` | 触发环回收的候选数量阈值 |
| `collect_cycles()` | 立即运行一次环回收 |
| `pause_cycles()`、`resume_cycles()` | 暂停、恢复自动环回收（例如在帧循环的关键段） |
| `memory_stats()` | 把上述统计打印到标准错误 |

### 布局查询与反射

`sizeof(T)`、`alignof(T)`、`offsetof(T, 字段)` 是编译期常量，见 [2.9 布局查询](02-types.md#210-布局查询)。`typename`、`fieldcount`、`fieldname`、`methodcount`、`methodname`、`invoke` 见 [6.8 运行时反射](06-user-types.md#68-运行时反射)。`addr_of(x)` 见 [10.2 裸指针](10-unsafe-ffi.md#102-裸指针-rawptrt)。

## 11.2 类型转换

| 写法 | 说明 |
|---|---|
| `int(x)`、`i64(x)`、`u8(x)`、`f64(x)`……（所有标量类型名） | 数值转换：浮点转整数向零截断；整数变窄时截断，变宽时按源类型做符号或零扩展；转 `bool` 时非零为 `true` |
| `string(s)` | `s` 是 `span<byte>` 或 `span<readonly byte>` 时复制这些字节为字符串；把数字转成文字请用 f 字符串 |
| `Kind(n)`、`os.Kind(n)` | 整数转枚举；`n` 不是该枚举的成员时运行期 panic |
| `vector<T>(s)` | 复制一个 span 得到新的 vector |
| `rawptr<T>(地址)` | 只能在 `unsafe` 块中使用 |

字符串转整数用 `parse_int`；没有内置的浮点数解析。

```vlang
enum Color { RED, GREEN, BLUE }
func main() {
    println(int(3.9), int(-3.9), u8(300), bool(2));
    let c = Color(2);
    println(int(c), f"{2.5 * 2.0:.1f}");
    let text = "héllo";
    println(string(text.bytes().span(0, 3)));
}
```
```text
3 -3 44 true
2 5.0
hé
```

## 11.3 字符串格式化

f 字符串 `f"...{表达式:格式}..."` 把表达式的值插入文字中，`{{` 和 `}}` 表示花括号本身。格式说明的语法是：

```text
[对齐][0][宽度][.精度][类型]
```

- 对齐：`<` 左对齐，`>` 右对齐。数字默认右对齐，字符串、`bool` 和指针默认左对齐。
- `0`：数字右对齐时在符号之后补零。
- 宽度：最小宽度（按字节）。
- 精度：浮点数的小数位数（默认 6）；字符串最多保留的字节数。
- 类型：`d` 十进制、`x`/`X` 十六进制、`o` 八进制、`b` 二进制、`c` 字符（用于整数和枚举）；`f` 定点、`e` 科学计数法（用于数字）；`s` 字符串。非十进制的负数按类型宽度显示补码。

```vlang
func main() {
    let n = 255;
    let name = "vLang";
    println(f"[{n:5}] [{n:<5}] [{n:05}] [{n:x}] [{n:X}] [{n:o}] [{n:b}]");
    println(f"[{3.14159:.2f}] [{1500.0:e}] [{name:8}] [{name:>8}] [{name:.2}]");
    println(f"{{literal}} {65:c} {i8(-1):x}");
}
```
```text
[  255] [255  ] [00255] [ff] [FF] [377] [11111111]
[3.14] [1.500000e+03] [vLang   ] [   vLang] [vL]
{literal} A ff
```

## 11.4 内置类型的方法

越界访问、对空容器取 `front()`/`back()` 等错误会在运行期 panic：打印原因并终止进程。下表中注明“不 panic”的方法在这些情况下返回零值。

### `string`

字符串是不可变的字节序列（通常是 UTF-8）。长度和下标都按字节计算。

| 签名 | 说明 |
|---|---|
| `len() -> int` | 字节数 |
| `s[i] -> byte` | 第 i 个字节；越界 panic |
| `bytes() -> span<readonly byte>` | 不复制的字节视图 |
| `substr(pos: int, len: int) -> string` | 子串；范围自动收窄，`len` 为负表示到末尾；不 panic |
| `find(sub: string) -> int` | 第一次出现的位置，没有时为 -1 |
| `contains(sub: string) -> bool` | 是否包含 |
| `char_at(i: int) -> int` | 第 i 个字节，越界时为 -1 |
| `replace(from: string, to: string) -> string` | 替换第一次出现 |
| `to_upper() -> string`、`to_lower() -> string` | ASCII 大小写转换 |
| `trim() -> string` | 去掉首尾的 ASCII 空白 |
| `split(sep: string) -> vector<string>` | 按分隔符拆分，保留空段 |

字符串支持 `+` 连接、`==` `!=` `<` `<=` `>` `>=` 按字节比较，`for b in s` 逐字节遍历。

```vlang
func main() {
    let s = "  Hello, vLang  ".trim();
    println(s.len(), s.find("vLang"), s.contains("ell"), s.substr(7, -1));
    println(s.to_upper(), s.replace("l", "L"), s.char_at(100));
    let parts = "a,,b".split(",");
    println(parts.len(), f"[{parts[1]}]", s[0]);
}
```
```text
12 7 true vLang
HELLO, VLANG HeLlo, vLang -1
3 [] 72
```

### `vector<T>`

| 签名 | 说明 |
|---|---|
| `vector<T>()`、`vector<T>(n)`、`vector<T>(n, fill)`、`[a, b, c]` | 构造：空、n 个零值、n 个 fill、列表字面量 |
| `push(x: T)` | 追加到末尾 |
| `pop() -> T` | 移除并返回最后一个元素；为空时返回零值，不 panic |
| `v[i]`、`get(i: int) -> T`、`set(i: int, x: T)` | 读写元素；越界 panic |
| `front() -> T`、`back() -> T` | 第一个、最后一个元素；为空时 panic |
| `insert(i: int, x: T)` | 在位置 i（0..len）插入 |
| `erase(i: int)` | 删除位置 i 的元素 |
| `len() -> int`、`cap() -> int`、`empty() -> bool` | 长度、容量、是否为空 |
| `reserve(n: int)`、`clear()` | 预留容量、清空 |
| `resize(n: int)`、`resize(n: int, fill: T)` | 改变长度，新元素为零值或 fill |
| `span() -> span<T>`、`span(pos: int, count: int) -> span<T>` | 借用全部或一段元素，不复制 |

```vlang
func main() {
    let v: vector<int> = [3, 1, 4];
    v.push(1);
    v.insert(0, 9);
    v.erase(2);
    println(v.len(), v.front(), v.back(), v[1]);
    let total = 0;
    for x in v.span(1, 3) { total += x; }
    println(total, v.pop(), v.len());
}
```
```text
4 9 1 3
8 1 3
```

### `map<K, V>`

| 签名 | 说明 |
|---|---|
| `m[k] = v`、`set(k: K, v: V)` | 设置 |
| `m[k]`、`get(k: K) -> V` | 读取；键不存在时**插入零值**并返回它，不 panic |
| `contains(k: K) -> bool` | 键是否存在（读取前用它判断，避免插入零值） |
| `erase(k: K)` | 删除；键不存在时什么也不做 |
| `len() -> int`、`empty() -> bool`、`reserve(n: int)`、`clear()` | |
| `keys() -> vector<K>` | 所有键的副本，顺序不确定 |

`for k in m` 遍历所有键，顺序不确定。

```vlang
func main() {
    let ages: map<string, int>;
    ages["ann"] = 31;
    ages.set("bob", 27);
    println(ages.contains("eve"), ages.len());
    println(ages["eve"], ages.contains("eve"), ages.len());
    ages.erase("eve");
    println(ages["ann"] + ages.get("bob"));
}
```
```text
false 2
0 true 3
58
```

### `deque<T>` 与 `queue<T>`

`deque<T>` 是双端队列：`push_front(x)`、`push_back(x)`、`pop_front() -> T`、`pop_back() -> T`（为空时返回零值）、`d[i]`、`get(i)`、`set(i, x)`、`front()`、`back()`（为空或越界时 panic）、`len()`、`cap()`、`empty()`、`reserve(n)`、`resize(n [, fill])`、`clear()`。构造：`deque<T>()`、`deque<T>(n [, fill])`。

`queue<T>` 是先进先出队列：`push(x)`、`pop() -> T`（为空时返回零值）、`front()`、`back()`（为空时 panic）、`len()`、`cap()`、`empty()`、`reserve(n)`、`clear()`。它没有下标访问。

```vlang
func main() {
    let d: deque<int>;
    d.push_back(2);
    d.push_front(1);
    d.push_back(3);
    println(d.len(), d[0], d.back(), d.pop_front(), d.front());
    let q: queue<string>;
    q.push("a");
    q.push("b");
    println(q.pop(), q.len(), q.pop(), q.pop() == "");
}
```
```text
3 1 3 1 2
a 1 b true
```

### 定长数组 `[N]T` 与 `span<T>`

定长数组：`a[i]`（越界 panic）、`len() -> int`、`span()`、`span(pos, count)`。

`span<T>` 和 `span<readonly T>` 是借用的视图（规则见 [2.5 视图](02-types.md#25-视图-spant)）：

| 签名 | 说明 |
|---|---|
| `s[i]`、`len() -> int`、`empty() -> bool` | 元素与长度；`for x in s` 遍历 |
| `span()`、`span(pos: int, count: int)` | 子视图 |
| `fill(x: T)` | 把所有元素设为 x（不能用于只读视图，也不能用于含字符串、对象等受管字段的元素） |
| `copy_from(src: span<readonly T>)` | 从 src 复制（允许重叠），src 比自己长时 panic；限制同 `fill` |
| `read_u16(off)`、`read_i16`、`read_u32`、`read_i32`、`read_u64`、`read_i64` | 只用于字节视图：在字节偏移 off 处按小端读取 |
| `write_u16(off, v)`……`write_i64(off, v)` | 只用于可写的字节视图：按小端写入 |
| `raw_ptr() -> rawptr<T>` | 首元素的地址，只能在 `unsafe` 中使用 |

```vlang
func main() {
    let buf: [8]byte;
    let bytes = buf.span();
    bytes.write_u32(0, 0x11223344);
    bytes.write_u16(4, 0xBEEF);
    println(f"{buf[0]:x} {buf[3]:x} {bytes.read_u16(4):x} {bytes.read_u32(0):x}");
    let half = bytes.span(4, 4);
    half.fill(7);
    println(buf[3], buf[4], buf[7], half.len());
}
```
```text
44 11 beef 11223344
17 7 7 4
```

### `weak T`、`rawptr<T>`、同步类型与原子类型

- `weak T`：`get() -> T` 返回强引用，目标已经释放时为 `nil`。见 [8.3 弱引用](08-memory.md#83-弱引用)。
- `rawptr<T>`：`addr()`、`offset(n)`、`add_bytes(n)`、`read()`、`write(v)`、`volatile_read()`、`volatile_write(v)`、`as_span(len [, owner])`，全部只能在 `unsafe` 中使用。见 [10.2 裸指针](10-unsafe-ffi.md#102-裸指针-rawptrt)。
- `channel<T>`、`mutex`、`rwlock`、`condvar`、`once`、`cancel_token`、`atomic<T>` 的方法见 [9. 并发](09-concurrency.md)。

## 11.5 `std` 模块

```vlang ignore
import std;
```

| 签名 | 说明 |
|---|---|
| `std.clock_ms() -> float` | 单调时钟，从第一次调用开始的毫秒数（第一次返回 0） |
| `std.time() -> i64` | Unix 时间（秒） |
| `std.format_time(when: i64, fmt: string) -> string` | 按 `strftime` 格式把时间格式化为本地时间 |
| `std.sleep_ms(ms: int)` | 休眠 |
| `std.after(ms: i64) -> channel<bool>` | 经过 ms 毫秒后可以从返回的通道收到一个值，常用于 `select` 超时 |
| `std.pool() -> Executor`、`std.threads() -> Executor` | 运行时的工作窃取线程池；每个任务一个新线程。见 [9.8](09-concurrency.md#98-执行器) |
| `std.set_default_executor(ex: Executor)`、`std.default_executor() -> Executor` | 换掉、取得整个程序的默认执行器 |
| `std.parallel_for(..., on: ex)` 等 | 并行循环的帮手任务交给 ex，见 [9.6](09-concurrency.md#96-数据并行) |
| `std.rand() -> int`、`std.srand(seed: int)` | C 库的伪随机数 |
| `std.counters_enabled() -> bool` | 是否已启用当前进程的按线程分配/引用计数统计（环境变量 `VLANG_COUNTERS=1` 启动时自动开启，默认关闭） |
| `std.set_counters(on: bool)` | 开启或关闭按线程分配/引用计数统计 |
| `std.reset_counters()` | 将当前线程的分配/释放/retain/release 计数器清零 |
| `std.alloc_counters() -> (i64, i64, i64, i64)` | 返回当前线程的 `(allocs, frees, retains, releases)` |
| `std.thread_allocs() -> i64`、`std.thread_frees() -> i64` | 当前线程累计的堆对象分配与释放次数 |
| `std.thread_retains() -> i64`、`std.thread_releases() -> i64` | 当前线程累计的 `vlang_retain` 与 `vlang_release` 调用次数 |

### `cpu` 模块

```vlang ignore
import cpu;
```

| 签名 | 说明 |
|---|---|
| `cpu.has("扩展名") -> bool` | 运行这个程序的 CPU 有没有这个扩展；参数必须直接写扩展名，`if (cpu.has("v")) { ... }` 里可以调用标了 `@target_feature("v")` 的函数，见 [2.9.1](02-types.md#291-按-cpu-扩展编译target_feature-与-cpuhas) |
| `cpu.vector_bytes() -> int` | 向量寄存器的字节数；没有向量单元时为 0 |

`--freestanding` 时不能导入 `cpu`。

## 11.6 `os` 模块

`os` 是宿主操作系统的接口（Linux、macOS 和 vOS），在 `--freestanding` 下不可用。返回 `error` 的函数在失败时给出 `os.Error`，它的 `kind()` 是 `os.Kind` 的成员，消息形如 `"open notes.txt: No such file or directory"`。

```vlang ignore
pub enum Kind { OTHER, NOT_FOUND, EXISTS, PERMISSION, NOT_DIR, IS_DIR, NOT_EMPTY,
                INVALID, INTERRUPTED, BROKEN_PIPE, NO_SPACE, WOULD_BLOCK }
pub class Error extends error { let number: readonly int; /* errno */ }
```

`err.kind() == os.Kind.NOT_FOUND` 这样比较错误种类；枚举成员必须带上枚举名，`os.NOT_FOUND` 是错误的写法。`os.Signal` 列出了信号编号（`os.SIGINT`、`os.SIGTERM` 等，按 Linux 编号）。

### 环境与进程信息

| 签名 | 说明 |
|---|---|
| `args() -> vector<string>` | 命令行参数，第一个是程序名 |
| `env(name: string) -> string` | 环境变量，不存在时为 `""` |
| `environ() -> vector<string>` | 所有 `名字=值` |
| `set_env(name: string, value: string) -> error` | 设置环境变量 |
| `pid() -> int`、`uid() -> int` | 进程号、用户号 |
| `user_name(uid: int) -> string`、`group_name(gid: int) -> string` | 用户名、组名，查不到时返回数字 |
| `cwd() -> (string, error)`、`chdir(path: string) -> error` | 当前目录 |
| `exit(code: int)` | 立即结束进程 |

### 文件

`os.File` 是打开的文件，对象释放时自动关闭。

| 签名 | 说明 |
|---|---|
| `open(path: string, mode: string) -> (File, error)` | mode：`"r"`、`"w"`（截断）、`"a"`（追加）、`"r+"` |
| `stdin()`、`stdout()`、`stderr() -> File` | 标准流 |
| `from_fd(fd: int, name: string) -> (File, error)` | 接管一个已有的描述符 |
| `read_file(path: string) -> (string, error)` | 读入整个文件 |
| `write_file(path: string, data: string) -> error`、`append_file(...)` | 写入、追加整个文件 |
| `File.read(max: int) -> (string, error)` | 最多读 max 字节，末尾时为 `""` |
| `File.read_all() -> (string, error)`、`File.readln() -> (string, bool)` | 读到末尾、读一行 |
| `File.write(data: string) -> error`、`File.flush() -> error` | 写入、刷新 |
| `File.read_into(buf: span<byte>) -> (int, error)` | 读到缓冲区，返回字节数 |
| `File.write_bytes(data: span<readonly byte>) -> error` | 写入字节 |
| `File.seek(offset: i64) -> error`、`File.is_terminal() -> bool`、`File.fd() -> int`、`File.close()` | |

### 文件系统

| 签名 | 说明 |
|---|---|
| `stat(path) -> (Stat, error)`、`lstat(path) -> (Stat, error)` | 文件信息；`lstat` 不跟随符号链接 |
| `exists(path) -> bool`、`is_dir(path) -> bool` | |
| `list_dir(path) -> (vector<string>, error)` | 排好序的目录项，不含 `.` 和 `..` |
| `mkdir(path)`、`remove(path)`、`rename(from, to)` | 都返回 `error`；`remove` 删除文件或空目录 |
| `chmod(path, mode)`、`chown(path, uid, gid)`、`set_times(path, atime, mtime)` | |
| `symlink(target, path)`、`link(target, path)`、`readlink(path) -> (string, error)` | |

`os.Stat` 的字段：`size`、`mode`（权限位）、`type`（`'f'` 文件、`'d'` 目录、`'l'` 符号链接、`'c'`、`'b'`、`'p'`、`'s'`）、`uid`、`gid`、`links`、`inode`、`device`、`rdevice`、`blocks`、`atime`、`mtime`、`ctime`；方法 `is_file()`、`is_dir()`、`is_symlink()`。

### 子进程、管道与信号

| 签名 | 说明 |
|---|---|
| `run(command: vector<string>) -> (int, error)` | 运行并等待，返回退出码 |
| `output(command: vector<string>) -> (string, error)` | 运行并取得标准输出；退出码非零时也返回 error |
| `start(command, input: File, output: File) -> (Process, error)` | 启动而不等待；input/output 为 `nil` 时继承 |
| `Process.wait() -> (int, error)`、`Process.kill(signal: int) -> error` | 被信号终止时退出码为 128 + 信号 |
| `pipe() -> (File, File, error)` | 读端、写端 |
| `kill(pid: int, signal: int) -> error` | |
| `signals(list: vector<int>) -> channel<int, 16>` | 让这些信号送到通道而不是终止进程 |

### 终端

`terminal_size() -> (int, int, error)` 返回列数和行数；`raw_mode() -> error` 关闭回显和行缓冲（进程退出时自动恢复）；`restore_mode()` 立即恢复。

```vlang
import os;

func main() {
    let path = "notes.txt";
    let err = os.write_file(path, "one\ntwo\n");
    if (err != nil) { eprintln(err); return; }
    let text, rerr = os.read_file(path);
    println(text.len(), rerr, os.exists(path));
    let info, serr = os.stat(path);
    println(info.size, info.is_file(), serr);
    let missing, merr = os.read_file("no-such-file");
    println(missing == "", merr.kind() == os.Kind.NOT_FOUND);
    println(os.remove(path), os.exists(path));
}
```
```text
8 nil true
8 true nil
true true
nil false
```

## 11.7 `sys` 模块

`sys` 是比 `os` 更底层的系统接口，给显示服务、设备驱动这类程序使用：文件描述符、`mmap`、`poll`/`epoll`、`eventfd`、`timerfd`、`memfd`、Unix 套接字和传递文件描述符。它沿用 `os.Kind` 的错误种类，结构和常量的数值与 Linux 相同；Linux 专有的功能在其他系统上返回 `ENOSYS` 错误。

| 分类 | 签名 |
|---|---|
| 描述符 | `close(fd) -> error`、`read(fd, buf: span<byte>) -> (int, error)`、`write(fd, data: span<readonly byte>) -> (int, error)`、`ftruncate(fd, len: i64) -> error`、`fcntl(fd, cmd, arg: i64) -> (int, error)`、`set_nonblocking(fd, on: bool) -> error`、`set_cloexec(fd, on: bool) -> error`、`ioctl(fd, request: u64, arg: u64) -> (int, error)` |
| 密封 | `add_seals(fd, seals: int) -> error`、`get_seals(fd) -> (int, error)`；常量 `F_SEAL_SEAL`、`F_SEAL_SHRINK`、`F_SEAL_GROW`、`F_SEAL_WRITE` |
| 内存映射 | `mmap(fd, len: i64, prot: int, flags: int, offset: i64) -> (Mapping, error)`；`Mapping.bytes() -> span<byte>`（视图持有映射）、`Mapping.unmap()`，对象释放时自动解除映射；常量 `PROT_NONE`、`PROT_READ`、`PROT_WRITE`、`MAP_SHARED`、`MAP_PRIVATE`、`MAP_ANONYMOUS`（fd 为 -1 时得到匿名内存） |
| 轮询 | `struct PollFd { fd: int; events: i16; revents: i16 }`、`poll(fds: span<PollFd>, timeout_ms: int) -> (int, error)`（-1 一直等待）；常量 `POLLIN`、`POLLPRI`、`POLLOUT`、`POLLERR`、`POLLHUP`、`POLLNVAL` |
| epoll | `struct EpollEvent { events: u32; data: u64 }`、`epoll_create() -> (int, error)`、`epoll_ctl(epfd, op, fd, events: u32, data: u64) -> error`、`epoll_wait(epfd, events: span<EpollEvent>, timeout_ms) -> (int, error)`；常量 `EPOLLIN`……`EPOLLET`、`EPOLL_CTL_ADD`/`DEL`/`MOD` |
| 事件与定时器 | `memfd_create(name, flags) -> (int, error)`（`MFD_ALLOW_SEALING`）、`eventfd(initial, flags) -> (int, error)`（`EFD_SEMAPHORE`、`EFD_NONBLOCK`）、`timerfd_create(flags) -> (int, error)`（`TFD_NONBLOCK`）、`timerfd_set(fd, initial_ns: i64, interval_ns: i64) -> error`、`monotonic_ns() -> i64` |
| Unix 套接字 | `unix_listen(path, type) -> (int, error)`、`unix_connect(path, type) -> (int, error)`、`accept(fd) -> (int, error)`、`socketpair(type) -> (int, int, error)`、`send_fds(fd, data, fds: span<readonly int>) -> (int, error)`（最多 32 个描述符）、`recv_fds(fd, buf, fds: span<int>) -> (int, int, error)`；常量 `SOCK_STREAM`、`SOCK_DGRAM`、`SOCK_SEQPACKET` |

```vlang
import sys;

func main() {
    let a, b, err = sys.socketpair(sys.SOCK_STREAM);
    if (err != nil) { eprintln(err); return; }
    let msg = "ping";
    let sent, werr = sys.write(a, msg.bytes());
    let buf: [16]byte;
    let got, rerr = sys.read(b, buf.span());
    println(sent, got, string(buf.span(0, got)), werr, rerr);
    sys.close(a);
    sys.close(b);
}
```
```text
4 4 ping nil nil
```

## 11.8 `net` 模块

`net` 提供最基本的 IPv4 TCP 与 UDP 套接字，以整数描述符表示，失败时返回 -1（不返回 error）。

| 签名 | 说明 |
|---|---|
| `tcp_listen(port: int) -> int` | 在所有地址上监听 |
| `tcp_accept(fd: int) -> int` | 接受一个连接 |
| `tcp_connect(host: string, port: int) -> int` | 连接，host 可以是域名 |
| `tcp_send(fd: int, data: string) -> int` | 发送，返回已发送的字节数（可能只发送一部分） |
| `tcp_recv(fd: int, max: int) -> string` | 接收最多 max 字节，对方关闭或出错时为 `""` |
| `close(fd: int)` | 关闭 |
| `udp_socket() -> int`、`udp_bind(fd: int, port: int) -> int` | UDP 套接字与绑定（成功为 0） |
| `udp_sendto(fd, host: string, port, data: string) -> int` | host 必须是数字形式的 IPv4 地址 |
| `udp_recvfrom(fd, max: int) -> string` | 接收一个数据报（不报告发送方） |

需要错误信息、非阻塞或 `poll` 的网络程序可以改用 `sys` 的描述符接口。

## 11.9 `tls` 模块

`tls` 提供 TLS 1.2 / 1.3 客户端连接（OpenSSL 3），也可以用同一个接口建立明文 TCP 连接（`Config.plain`），供既可能加密也可能不加密的协议使用（HTTP、WebSocket）。地址可以是域名、IPv4 或 IPv6。导入 `tls`、`http` 或 `websocket` 的程序要链接 `-lssl -lcrypto`：vlangc 自己链接时会自动加上（OpenSSL 在 `$VLANG_OPENSSL_DIR`，或 macOS 上 Homebrew 的 `openssl@3`）；用 `-emit-ir` 交给别的工具链接时（例如 vOS 的 `toolchain/vlang-vos`）需要自己加。运行时编译时没有 OpenSSL 的头文件，TLS 连接会失败并报告 "TLS is not available"。

| 签名 | 说明 |
|---|---|
| `connect(host: string, port: int) -> (Conn, error)` | TLS 连接，按系统的 CA 证书检查服务器证书与主机名 |
| `dial(host: string, port: int, config: Config) -> (Conn, error)` | 按 `config` 连接 |
| `Config.ca_file: string` | 改用这个 PEM 文件里的 CA 证书 |
| `Config.insecure: bool` | 不检查证书与主机名 |
| `Config.plain: bool` | 不用 TLS，明文 TCP |
| `Config.alpn: string` | 提供的应用层协议，逗号分隔，例如 `"h2,http/1.1"` |
| `Config.timeout_ms: int` | 连接与每次读写的超时；0 表示一直等待 |
| `Config.server_name: string` | 证书上应有的名字（也用作 SNI），与连接的地址不同时填写，例如按 IP 连接一台证书写着 `localhost` 的机器 |
| `Conn.read(max: int) -> (string, error)` | 至多 max 字节，有数据就返回；连接结束时为 `""` |
| `Conn.read_into(buf: span<byte>) -> (int, error)` | 读入 buf，返回字节数，结束时为 0 |
| `Conn.read_all() -> (string, error)` | 读到对方关闭连接 |
| `Conn.write(data: string) -> error`、`write_bytes(data: span<readonly byte>) -> error` | 写入全部数据 |
| `Conn.protocol() -> string` | TLS 版本，例如 `"TLSv1.3"`；明文连接为 `""` |
| `Conn.alpn() -> string` | 服务器选中的应用层协议，没有时为 `""` |
| `Conn.set_timeout(ms: int)` | 改变之后每次读写的超时；0 表示一直等待 |
| `Conn.fd() -> int` | 底层套接字，可交给 `sys.poll`；关闭后为 -1 |
| `Conn.close()` | 发送 close_notify 并关闭；对象释放时自动关闭 |
| `sha1(data: string) -> string` | 20 字节的 SHA-1 摘要，给需要它的协议使用（如 WebSocket 握手），不用于安全目的 |
| `random_bytes(n: int) -> string` | n 个来自密码学随机源的字节 |

`Config` 的零值就是安全的设置：TLS、检查证书和主机名。错误是 `tls.Error`，内容说明原因，例如 `TLS handshake with 127.0.0.1: certificate verify failed: IP address mismatch`。对方不发 close_notify 直接断开时，读到的是连接结束而不是错误。

```vlang ignore
import tls;

func main() {
    let conn, err = tls.connect("example.com", 443);
    if (err != nil) { println(err.message()); return; }
    let _ = conn.write("HEAD / HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n");
    let reply, _ = conn.read_all();
    println(conn.protocol(), reply.substr(0, reply.find("\r\n")));
}
```

## 11.10 `http` 模块

`http` 是建立在 `tls` 之上的 HTTP/1.1 客户端，支持 `http://` 与 `https://`。每个请求使用一个新连接（`Connection: close`），正文按 `Content-Length`、分块传输（`Transfer-Encoding: chunked`）或读到连接结束取得；不请求压缩（`Accept-Encoding: identity`）。GET 和 HEAD 跟随重定向（301、302、303、307、308），303 之后的任何方法改为 GET。

| 签名 | 说明 |
|---|---|
| `get(url: string) -> (Response, error)` | GET |
| `post(url: string, content_type: string, body: string) -> (Response, error)` | POST |
| `request(method: string, url: string) -> Request` | 创建请求，填写后交给 `send` |
| `send(req: Request) -> (Response, error)` | 发送请求 |
| `parse_url(url: string) -> (Url, error)` | 拆开绝对 URL：`scheme`、`host`（IPv6 不带方括号）、`port`、`path`（含查询，至少为 `"/"`）；`authority()` 是 Host 头的写法，`text()` 是完整 URL |
| `Request.headers: map<string, string>` | 原样发送；Host、Content-Length、Connection 由模块设置 |
| `Request.body: string`、`ca_file`、`insecure`、`server_name` | 正文；后三项同 `tls.Config` |
| `Request.timeout_ms: int` | 连接与每次读取的超时，0 表示 30 秒 |
| `Request.max_redirects: int` | 最多跟随几次，0 表示 5，-1 表示不跟随 |
| `Response.status`、`reason`、`version`、`body`、`url` | 状态码、原因短语、`"HTTP/1.1"`、正文、最终应答的 URL |
| `Response.headers: map<string, string>` | 名字为小写，重复的头用 `", "` 连接 |
| `Response.header(name: string) -> string` | 按名字取值（不区分大小写），没有时为 `""` |
| `Response.ok() -> bool` | 状态码是否为 2xx |

```vlang ignore
import http;

func main() {
    let r, err = http.get("https://example.com/");
    if (err != nil) { println(err.message()); return; }
    println(r.status, r.header("content-type"), r.body.len());

    let req = http.request("PUT", "https://example.com/items/1");
    req.headers["Content-Type"] = "application/json";
    req.body = "{\"name\": \"vLang\"}";
    req.timeout_ms = 5000;
    let resp, err2 = http.send(req);
    if (err2 == nil) { println(resp.status, resp.ok()); }
}
```

## 11.11 `websocket` 模块

`websocket` 是建立在 `tls` 之上的 WebSocket 客户端（RFC 6455），支持 `ws://` 与 `wss://`。分片的消息拼好后交出；服务器的 ping 在 `receive()` 里自动回 pong，pong 被跳过；客户端发出的帧按规定加掩码。

| 签名 | 说明 |
|---|---|
| `connect(url: string) -> (Conn, error)` | 握手并检查 `Sec-WebSocket-Accept` |
| `dial(url: string, opts: Options) -> (Conn, error)` | 按 `opts` 连接 |
| `Options.ca_file`、`insecure`、`server_name` | 同 `tls.Config` |
| `Options.timeout_ms: int` | 连接与握手的超时，0 表示 30 秒；握手之后 `receive()` 一直等待 |
| `Options.headers: map<string, string>` | 随握手发送，例如 `Authorization`、`Origin` |
| `Options.protocols: string` | 提供的子协议，逗号分隔 |
| `Options.max_message: int` | `receive()` 接受的最大消息，0 表示 64 MiB |
| `Options.pings: bool` | 为 true 时 `receive()` 回 pong 之后把这个 ping 交回（`kind` 为 `PING`，`data` 为内容），在 `sys.poll` 里等待的程序随即拿回控制，可以先发出排队的消息；分片消息中途的 ping 不影响这条消息，下一次 `receive()` 接着收 |
| `Conn.protocol: string` | 服务器选中的子协议，没有时为 `""` |
| `Conn.send_text(text: string) -> error`、`send_binary(data: string) -> error`、`send_bytes(data: span<readonly byte>) -> error` | 发送一条消息 |
| `Conn.ping(data: string) -> error` | 发送 ping |
| `Conn.receive() -> (Message, error)` | 下一条消息；对方关闭时得到 `kind` 为 `CLOSE` 的消息，并回应关闭 |
| `Conn.close(code: int, reason: string) -> error` | 发送关闭帧（正常关闭用 1000）并关闭连接 |
| `Conn.fd() -> int`、`pending() -> bool` | 给 `sys.poll` 用的套接字；`pending()` 为 true 时已有缓冲的数据，直接调用 `receive()`。`receive()` 会一直等到一条完整的消息，所以这样用时请打开 `Options.pings`，否则服务器的 ping 之后会一直等到下一条消息 |
| `Message.kind`、`data`、`close_code` | `TEXT`、`BINARY`、`CLOSE` 或 `PING`（`Options.pings`）；内容（关闭时为原因）；关闭码，对方没有给出时为 1005 |

```vlang ignore
import websocket;

func main() {
    let opts = new websocket.Options();
    opts.headers["Authorization"] = "Bearer token";
    let ws, err = websocket.dial("wss://example.com/ws", opts);
    if (err != nil) { println(err.message()); return; }
    let _ = ws.send_text("hello");
    let m, err2 = ws.receive();
    if (err2 == nil && m.kind == websocket.TEXT) { println(m.data); }
    let _ = ws.close(1000, "");
}
```

## 11.12 `protobuf` 模块

`protobuf` 是 Protocol Buffers 二进制格式的编码与解码，`protoc-gen-vlang` 生成的代码使用它（见 [12.10 protoc-gen-vlang](12-tools.md#1210-protoc-gen-vlang)），也可以直接使用。字节放在 `string` 里。

| 签名 | 说明 |
|---|---|
| `Writer.int32`、`int64`、`uint32`、`uint64`、`sint32`、`sint64`、`bool` `(field: int, v)` | varint 字段；负的 int32 与 int64 占十个字节，sint 用 zigzag |
| `Writer.fixed32`、`fixed64`、`sfixed32`、`sfixed64`、`float`、`double` `(field: int, v)` | 定长字段 |
| `Writer.bytes(field: int, s: string)` | string 与 bytes 字段，以及编码好的子消息 |
| `Writer.nested(field: int, w: Writer)` | 一个长度前缀字段，内容是另一个 Writer 写出的（打包的 repeated、map 条目） |
| `Writer.raw_varint`、`raw_fixed32`、`raw_fixed64`、`raw_bytes`、`tag(field, wire)` | 不带标签的值，用于打包的 repeated |
| `Writer.finish() -> string`、`len() -> int` | 编码结果，长度 |
| `new Reader(data: string)`、`Reader.done() -> bool` | 从头读；是否读完 |
| `Reader.tag() -> (int, int, error)` | 下一个字段的编号与线路类型（`VARINT`、`FIXED64`、`LEN`、`FIXED32` 等） |
| `Reader.varint() -> (u64, error)`、`fixed32() -> (u32, error)`、`fixed64() -> (u64, error)`、`bytes() -> (string, error)` | 读一个值 |
| `Reader.nested() -> (Reader, error)` | 长度前缀字段作为一个新的 Reader |
| `Reader.skip(wire: int) -> error` | 跳过一个字段 |
| `Reader.varints`、`fixed32s`、`fixed64s` `(wire: int, out: vector<...>) -> error` | repeated 标量，打包与不打包的都接受 |
| `zigzag32`、`zigzag64`、`unzigzag32`、`unzigzag64`、`f64_bits`、`f32_bits`、`f64_from_bits`、`f32_from_bits` | 值与线路上的整数之间的换算 |
| `wire_error(field: int, wire: int) -> error` | 线路类型与字段类型不符时的错误 |

```vlang
import protobuf;

func main() {
    let w = new protobuf.Writer();
    w.int32(1, 150);
    w.bytes(2, "testing");
    let r = new protobuf.Reader(w.finish());
    while (!r.done()) {
        let field, wire, _ = r.tag();
        if (wire == protobuf.VARINT) {
            let v, _ = r.varint();
            println(field, v);
        } else {
            let s, _ = r.bytes();
            println(field, s);
        }
    }
}
```
```text
1 150
2 testing
```

## 11.13 `testing` 模块

给 `vlangc test` 的测试函数使用（见 [12.3 测试](12-tools.md#123-vlangc-test)）。每个函数成功时返回 `nil`，失败时返回描述问题的 error，所以可以和 `try` 连用：

| 签名 | 说明 |
|---|---|
| `expect(ok: bool, what: string) -> error` | 条件不成立时失败 |
| `equal<T>(got: T, want: T, what: string) -> error` | 不相等时失败，消息为 `"what: got X, want Y"` |
| `ok(err: error, what: string) -> error` | err 不是 nil 时失败，消息带上 what |
| `fail(what: string) -> error` | 直接失败 |

```vlang
import testing;

func check() -> error {
    try testing.equal(2 + 2, 4, "sum");
    try testing.expect("abc".contains("b"), "contains");
    return testing.equal("a" + "b", "ba", "concat");
}

func main() { println(check()); }
```
```text
concat: got ab, want ba
```
