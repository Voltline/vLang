# vLang 语言参考

这是 vLang 的完整参考文档，对应编译器 vlangc 0.4 与 ABI v1。只想快速了解这门语言，先看仓库根目录的 [README](../../README.md)。

文档中所有的 ```` ```vlang ```` 代码块都是完整、可编译的例子，紧跟其后的 ```` ```text ```` 块是它的输出。`test.sh` 用 `tools/doctest.py` 编译运行全部例子，所以文档与编译器的行为保持一致。

## 目录

1. [词法结构](01-lexical.md)：源文件、注释、标识符、关键字、字面量
2. [类型](02-types.md)：标量、转换、`const`/`readonly`、字符串、数组、视图、容器、函数类型、布局查询
3. [表达式](03-expressions.md)：运算符与优先级、算术规则、调用与构造
4. [语句](04-statements.md)：声明、赋值、条件与循环、`match`、`defer`、条件编译
5. [函数与错误处理](05-functions.md)：函数、多返回值、闭包、`error` 与 `try`
6. [自定义类型](06-user-types.md)：`class`、`struct`、`union`、`enum`、`interface`、泛型、运算符重载、反射
7. [模块](07-modules.md)：`import`、`pub`、搜索路径、程序入口
8. [内存模型](08-memory.md)：引用计数、值与引用、弱引用、环回收、析构
9. [并发](09-concurrency.md)：`spawn`、可共享类型、通道、`select`、锁与原子类型
10. [unsafe 与 C 互操作](10-unsafe-ffi.md)：`unsafe`、裸指针、内联汇编、`extern "C"`、freestanding
11. [标准库](11-stdlib.md)：全局函数、内置类型的方法、`std`/`os`/`sys`/`net`/`tls`/`http`/`websocket`/`protobuf`/`testing`
12. [工具](12-tools.md)：`vlangc` 选项、`run`、`test`、`vlangfmt`、调试、增量编译、语言服务器、`bindgen`
13. [从旧写法迁移](13-migration.md)：已删除的写法和替代写法
14. [语法摘要](14-grammar.md)：EBNF

更深入的设计文档：

- [ABI v1](../abi.md)：数据布局、调用约定、运行时接口
- [内存模型](../memory-model.md)：引用计数与环回收的设计
- [值类型与视图](../value-types.md)：`struct`、`union`、`span`、`enum` 的设计
- [路线图](../roadmap.md)

## 一个完整的程序

```vlang
struct Item {
    let name: string;
    let count: int;
}

func parse(line: string) -> (Item, error) {
    let parts = line.split("=");
    if (parts.len() != 2) {
        return Item(name: "", count: 0), error(f"bad line: {line}");
    }
    let n = try parse_int(parts[1]);
    return Item(name: parts[0].trim(), count: int(n)), nil;
}

func main() -> int {
    let total = 0;
    for line in ["apple = 3", "pear = 5", "oops"] {
        let item, err = parse(line);
        if (err != nil) {
            eprintln("skip:", err);
            continue;
        }
        println(f"{item.name:<6}{item.count:>3}");
        total += item.count;
    }
    println("total", total);
    return 0;
}
```
```text
apple   3
pear    5
total 8
```
