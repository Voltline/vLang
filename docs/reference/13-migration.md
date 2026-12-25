# 13. 从旧写法迁移

vLang 早期（L25 时期以及 Phase 2 之前）的一些写法已经删除。编译器遇到这些写法时会报错并给出替代写法，本章把它们集中列出，方便迁移旧代码。

## 13.1 程序结构

| 旧写法 | 新写法 |
|---|---|
| `program Name { ... }`、`main { ... }` | `func main() { ... }` 或 `func main() -> int { ... }` |
| 源文件扩展名 `.l25` | `.vl`（导入时仍然能找到 `.l25` 文件，但请改名） |
| 省略返回类型的函数返回 `int` | 省略返回类型表示没有返回值（`void`）；需要返回值时写 `-> int` |
| 全局变量 | 顶层只能有 `const`；状态放进对象里传递 |
| `extern func f();` | `extern "C" func f();` |
| 模块中的声明默认可见 | 需要被其他模块使用的声明加 `pub`；`tools/migrate_pub.py` 可以自动补上 |

## 13.2 输入输出与内置函数

| 旧写法 | 新写法 |
|---|---|
| `output(x)`、`puts(s)`、`os.print(x)` | `println(x)`（或 `print(x)`，不换行） |
| `printf("...", x)` | `print(f"...{x}...")` |
| `input()`、`scanf(...)` | `let line = readln();`，再用 `parse_int(line)` |
| `itos(n)` | `f"{n}"` |
| `strlen(s)` | `s.len()` |
| `os.stoi(s)` | `parse_int(s)` |
| `std.exit(code)` | `os.exit(code)` |
| `os.argc`、`os.argv[i]` | `os.args().len()`、`os.args()[i]` |
| `os.getenv(name)` | `os.env(name)` |
| `os.getpid()`、`os.getcwd()` | `os.pid()`、`os.cwd()` |
| `os.file_size(path)` | `os.stat(path)` 结果的 `size` 字段 |
| `os.spawn(cmd)` | `os.run([...])` |
| `os.read_stdin()` | `os.stdin().read_all()` |
| `os.NOT_FOUND`、`os.SIGINT` | `os.Kind.NOT_FOUND`、`os.Signal.SIGINT`（枚举成员要带枚举名） |

## 13.3 类型与内存

| 旧写法 | 新写法 |
|---|---|
| `null` | `nil` |
| `long` | `i64` |
| `char` | `byte` |
| `[30]`（不写元素类型） | `[30]int` |
| `*Class`、`*int` | 类本身就是引用，写 `Class`；整数用值或 `vector<int>` |
| `&x`（取地址） | 直接传对象；需要修改调用方的值时返回新值；底层代码在 `unsafe` 中用 `addr_of(x)` |
| `*p`（解引用） | 用 `.` 访问成员；裸指针用 `p.read()` |
| `new int[n]`、`new float[n]` | `vector<int>(n)`、`vector<float>(n)` |
| `delete x;` | `x = nil;`（最后一个引用消失时自动释放） |
| `let p: Point;` 得到一个对象 | 类类型的变量默认是 `nil`，用 `let p = new Point();` 创建 |
| `condvar<T>`、`once<T>` 等 | 这些同步类型没有类型参数：`condvar`、`once` |
| 裸写的枚举成员 `Red` | `Color.Red`（`match` 的 `case` 里可以只写成员名） |

## 13.4 环回收与统计

旧的 `gc_*` 函数改成了描述引用计数与环回收的名字：

| 旧写法 | 新写法 |
|---|---|
| `gc_collect()` | `collect_cycles()` |
| `gc_count()` | `live_objects()` |
| `gc_bytes()` | `live_bytes()` |
| `gc_stats()` | `memory_stats()` |
| `gc_threshold()`、`gc_set_threshold(n)` | `cycle_threshold()`、`set_cycle_threshold(n)` |
| `gc_pause()`、`gc_resume()` | `pause_cycles()`、`resume_cycles()` |
| `gc_total_allocs()`、`gc_total_freed()`、`gc_total_collections()` | `total_allocs()`、`total_freed()`、`total_collections()` |

## 13.5 语法细节

| 旧写法 | 新写法 |
|---|---|
| `select` 中的 `case ch.recv():`、`default:` | 不写冒号，分支用花括号：`case ch.recv() { ... }` |
| 用关键字作变量名，如 `let int = 1;` | 换一个名字；关键字只能用作字段名和方法名 |
| `@if (...) { } else if (...) { }` | `@if (...) { } else @if (...) { }` |

## 13.6 迁移步骤

1. 用 `vlangc --check` 编译旧代码，按错误信息中的提示逐条替换；
2. 有多个模块时运行 `python3 tools/migrate_pub.py $(find . -name '*.vl')`，给被其他模块使用的声明加上 `pub`（`--dry-run` 只显示要做的修改）；
3. 用 `vlangfmt -w` 统一格式；
4. 用 `vlangc test` 或原有的测试确认行为没有变化。
