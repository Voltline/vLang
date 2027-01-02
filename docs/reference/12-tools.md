# 12. 工具

## 12.1 vlangc

```text
vlangc [run | test | lsp | bindgen] <源文件.vl | 头文件.h> [选项] [-- 程序参数...]
```

不带子命令时编译出可执行文件（默认名为源文件去掉扩展名）。

| 选项 | 说明 |
|---|---|
| `-o 文件` | 输出文件名 |
| `--check`、`-fsyntax-only` | 只检查（包括全部类型检查），不调用后端，不生成文件 |
| `run`、`--run` | 编译到临时文件并运行，结束后删除；`--` 之后的参数传给程序 |
| `-c`、`-S` | 输出目标文件（`.o`）、汇编（`.s`） |
| `-emit-ir`、`-emit-bc` | 输出 LLVM IR（`.ll`）、bitcode（`.bc`） |
| `-emit-ast`、`-emit-scope` | 输出语法树、作用域信息（调试编译器用） |
| `-emit-interface` | 输出各模块的接口元数据（JSON，`vlm` 第 1 版） |
| `-O0` … `-O3`、`-Os` | 优化级别 |
| `-g` | 生成调试信息，见 12.5 |
| `--target 三元组` | 交叉编译，例如 `riscv64-unknown-linux-musl` |
| `--freestanding`、`--no-alloc` | 见 [10.6](10-unsafe-ffi.md#106-freestanding-与无堆分配) |
| `--lifetime-placement` | 实验性对象分区，默认关闭，仅在宿主模式下生效 |
| `--cache-dir 目录`、`--no-cache` | 增量编译的缓存，见 12.6 |
| `-I 目录` | 模块搜索目录，见 [7.1](07-modules.md#71-import) |
| `-D 名字`、`-D 名字=值` | 条件编译标志，见 [4.9](04-statements.md#49-条件编译-if) |
| `-L 目录`、`-l 库`、`-Wl,参数` | 链接选项；也可以直接给出额外的 `.o`、`.a` 文件 |
| `-static`、`-shared` | 静态链接、生成共享库 |
| `-Werror`、`-w` | 警告视为错误、不显示警告 |
| `-ferror-limit=N` | 最多报告 N 个错误（默认 20，0 为不限制） |
| `--color=auto\|always\|never` | 诊断的颜色 |
| `-v`、`--verbose` | 显示执行的后端命令和各阶段耗时 |
| `-V`、`--version`、`-h`、`--help` | 版本、帮助 |

**对象分区**。启用 `--lifetime-placement` 时，编译器为 `return new Item()` 和
`items.push(new Item())` 等直接移交对象的表达式提供分配提示。通过局部变量间接移交的对象仍走普通分配路径。
宿主运行时按尺寸和提示分别管理小对象，引用计数、析构时机和对象地址语义不变。
对象含头部超过 256 字节时仍使用原来的大对象分配路径。使用此选项时，链接配套版本的运行时。

如需比较，可分别运行 `vlangc run bench/placement.vl` 和
`vlangc run --lifetime-placement bench/placement.vl`。输出依次是清空临时容器和保留容器后两次归还分配器的字节数，以及保留对象的校验和。
若两组对象的实际寿命相近，分区可能增加未用空间，建议先用目标负载验证。

**诊断**的格式是 `文件:行:列: error: [阶段] 消息`，下面一行显示源码并用 `^~~~` 标出位置，有时附带修改建议。阶段是词法分析、语法分析、语义分析或代码生成。

**环境变量：**

| 变量 | 作用 |
|---|---|
| `VLANG_PATH` | 额外的模块搜索目录，用 `:` 分隔 |
| `VLANG_CACHE` | 增量编译的缓存目录；`off` 表示不用缓存 |
| `VLANG_LEAK_CHECK=1` | 程序退出时报告没有释放的对象（运行程序时设置） |

## 12.2 vlangc run

```bash
vlangc run tools/hello.vl -- --name world
```

编译到临时目录并立即运行，退出码就是程序的退出码。适合脚本式的小程序和试验。

## 12.3 vlangc test

```text
vlangc test [目录或文件...] [-run 名字片段] [-v] [-timeout 秒] [-I 目录] [-D 标志] [-g] [-O...]
```

在给出的目录（默认当前目录）里递归查找 `*_test.vl` 文件，运行其中所有形如 `func test_名字() -> error` 的函数：返回 `nil` 表示通过，返回 error 表示失败并打印它的消息。每个测试在单独的进程里运行，所以一个测试 panic 或超时（默认 60 秒）不会影响其他测试。测试文件可以导入被测的模块，但不能有 `main`。

- `-run 片段` 只运行名字包含该片段的测试；
- `-v` 同时显示通过的测试和测试的输出；
- 全部通过时退出码为 0，否则为 1。

断言函数在内置模块 `testing` 中，见 [11.13](11-stdlib.md#1113-testing-模块)：

```vlang ignore
import testing;

func shout(s: string) -> string { return s.to_upper() + "!"; }

func test_shout() -> error {
    try testing.equal(shout("hi"), "HI!", "shout");
    return testing.expect(shout("").len() == 1, "empty input");
}
```

## 12.4 vlangfmt

```text
vlangfmt [-w | -l | --check] [文件或目录...]
```

把代码整理成统一的格式：按括号的层次用 4 个空格缩进，规范运算符和逗号两侧的空格。它保留原有的换行和注释，不会重排代码。格式化之后会再做一次词法分析，结果必须与格式化之前完全相同，否则拒绝写入。

| 选项 | 说明 |
|---|---|
| （无） | 把格式化后的结果打印到标准输出 |
| `-w` | 直接改写文件 |
| `-l` | 列出格式不规范的文件 |
| `--check` | 同 `-l`，有不规范的文件时退出码为 1（用于 CI） |

## 12.5 调试

`-g` 生成 DWARF 调试信息，包括行号、函数、局部变量和参数、`struct`/类的字段，可以用 gdb 或 lldb 按源码单步、设置断点、查看变量。`-g` 与 `-O0` 搭配时调试体验最好。运行期 panic 会打印原因和源码位置；对 `nil` 访问成员、越界访问都会指出是哪一行。

```bash
vlangc -g -O0 app.vl -o app
lldb ./app        # b app.vl:42, run, frame variable ...
```

## 12.6 增量编译

链接可执行文件时，vlangc 把整个程序的 IR 按源文件拆成多个模块，以每个模块的 IR 为键把目标文件缓存起来，只重新编译 IR 有变化的模块，并行编译多个模块。缓存键包含编译选项和编译器版本，所以复用的目标文件与重新编译的结果完全相同；只改了注释或另一个模块的实现时，大部分模块都不需要重新编译。

缓存目录依次取 `--cache-dir`、`$VLANG_CACHE`、`$XDG_CACHE_HOME/vlang`、`~/.cache/vlang`；超过 14 天未使用的条目会被自动清理。`--no-cache` 或 `VLANG_CACHE=off` 关闭缓存，整个程序一起编译。

`-emit-interface` 输出每个模块的接口元数据：依赖的模块、源码与接口的哈希值，以及所有 `pub` 声明的签名。

## 12.7 语言服务器

`vlangc lsp [-I 目录...]` 通过标准输入输出提供 LSP 服务：

- 诊断：与编译器完全相同的错误和警告，编辑时自动更新（使用编辑器中尚未保存的内容）；
- 悬停：变量的类型，函数和方法的签名；
- 跳转到定义，包括跳进被导入的模块；
- 文档符号；
- 补全：`模块.`、`值.` 和 `枚举.` 之后的成员，光标处作用域里的局部变量、参数和顶层名字，以及关键字。每一项带签名或类型，以及声明前紧挨着的 `//` 注释；
- 签名提示：写调用的实参时显示被调函数的签名，并标出正在写第几个参数。内置的 `std`、`net` 函数和 `os` 模块的函数一样带参数名，例如 `func tcp_connect(host: string, port: int) -> int`。

正在写的代码通常还不完整：缺分号，括号或代码块还没闭合。补全和签名提示先按原样分析，不行就截到光标处、补上还没闭合的括号再分析，最后只用文件里的 `import` 分析，所以 `net.` 之后总能列出模块的成员。

每次分析在单独的子进程里运行编译器前端，所以编辑器里的错误代码不会让服务器崩溃。Neovim 和 vim-lsp 的配置见仓库的 [README](../../README.md#language-server)。

## 12.8 编辑器支持

`editors/vim` 是 Vim 插件，提供语法高亮、缩进设置和在 `import` 上用 `gf` 打开模块。`editors/vscode` 是 VS Code 扩展，提供 `.vl` 与 `.vsl` 的语法高亮、括号与注释设置、代码片段、用 `vlangfmt` 格式化、运行与测试当前文件，并启动 `vlangc lsp` 提供上一节的功能。安装方法见 [README](../../README.md)。

## 12.9 bindgen

`vlangc bindgen header.h -o bindings.vl` 从 C 头文件生成 vLang 声明，见 [10.7](10-unsafe-ffi.md#107-由-c-头文件生成绑定)。

## 12.10 protoc-gen-vlang

`protoc-gen-vlang` 是 protoc 的插件，为 `.proto` 文件生成使用 [`protobuf` 模块](11-stdlib.md#1112-protobuf-模块) 的 vLang 代码。`make protoc-gen-vlang` 在仓库根目录构建它：

```sh
protoc --plugin=protoc-gen-vlang=./protoc-gen-vlang -Iproto --vlang_out=gen chat/message.proto chat/common.proto
```

`chat/message.proto` 生成 `gen/chat/message_pb.vl`，用 `import chat.message_pb;` 导入（`gen` 作为主程序所在目录或 `-I` 目录）。一次生成要把互相引用的文件都列出来；生成的文件按别名 `chat_common_pb` 导入它用到的其他文件。

- 每个消息生成一个 `pub class`，每个枚举生成一个 `pub enum : i32`。嵌套的名字用 `_` 连接：`Outer.Inner` 是 `Outer_Inner`。
- 字段类型：`int32`、`sint32`、`sfixed32` 为 `int`，`int64`、`sint64`、`sfixed64` 为 `i64`，`uint32`、`fixed32` 为 `u32`，`uint64`、`fixed64` 为 `u64`，`float` 为 `f32`，`double` 为 `f64`，`string` 与 `bytes` 为 `string`，消息为类的引用（没有时为 `nil`），`repeated` 为 `vector<T>`，`map<K, V>` 为 `map<K, V>`。
- 与关键字同名的字段加 `_`：`default` 是 `default_`。
- 隐式存在的字段（proto3 的普通字段）为零值时不写出。`optional` 字段、proto2 的可选字段和 oneof 中的标量另有 `has_名字: bool`；oneof 中的消息以 `nil` 表示没有。`名字_case() -> int` 返回 oneof 中已设置的成员的字段编号，没有时为 0；解码到一个成员时清除其他成员。
- `encode() -> string` 编码；`decode(data: string) -> error` 把 data 中的字段合并进来，未知字段被跳过。
- 不支持 group 和扩展；未知字段解码时丢弃。

```vlang ignore
import chat.message_pb;

func main() {
    let m = new message_pb.Message();
    m.text = "hello";
    m.tags.push("greeting");
    let back = new message_pb.Message();
    let err = back.decode(m.encode());
    println(err == nil, back.text, back.tags.len());
}
```
