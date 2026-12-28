# 7. 模块

## 7.1 import

一个 `.vl` 文件就是一个模块。`import a.b;` 导入文件 `a/b.vl`，之后用路径的最后一段访问它的成员：`b.函数()`、`new b.类()`、`b.枚举.成员`、`b.常量`。

```vlang module geo/shapes.vl
pub const UNIT = 1.0;

pub struct Point {
    let x: f64;
    let y: f64;
}

pub enum Kind { Dot, Line }

pub func origin() -> Point { return Point(x: 0.0, y: 0.0); }

pub func distance2(a: Point, b: Point) -> f64 {
    return square(a.x - b.x) + square(a.y - b.y);
}

func square(v: f64) -> f64 { return v * v; }
```

```vlang
import geo.shapes;
import geo.shapes as g;

func main() {
    let p = shapes.Point(x: 3.0, y: 4.0);
    let k = g.Kind.Line;
    println(shapes.distance2(shapes.origin(), p), shapes.UNIT, int(k));
}
```
```text
25.000000 1.000000 1
```

上面的 `geo/shapes.vl` 与主程序放在同一个目录下。

- 最后一段同名的两个模块用 `import a.b as c;` 起别名。`as` 只在这里有特殊含义，不是关键字。
- 模块可以互相导入（允许循环导入），同一个模块只加载一次。
- 被导入的模块不能有 `main`。
- 各个文件里的顶层声明顺序随意，可以引用后面才声明的名字。

**搜索顺序。** `import a.b;` 依次在这些目录里查找 `a/b.vl`：

1. 正在编译的这个文件所在的目录；
2. 主程序所在的目录；
3. 命令行 `-I 目录` 给出的目录，按给出的顺序；
4. 环境变量 `VLANG_PATH` 中的目录（用 `:` 分隔）；
5. 编译器安装位置旁边的 `<prefix>/lib/vlang`。

## 7.2 pub 与可见性

只有写了 `pub` 的顶层声明才能在其他模块中使用：`pub func`、`pub class`、`pub struct`、`pub union`、`pub enum`、`pub interface`、`pub const`、`pub extern "C" func`。`pub` 写在属性（如 `@align`、`export`）之前。可见的类型，它的字段和方法都可见。

在其他模块里使用没有 `pub` 的声明目前是警告，以后会改为错误。`tools/migrate_pub.py` 可以给已有模块中被其他模块用到的声明补上 `pub`。

下面的程序用了 `geo/shapes.vl` 中没有 `pub` 的 `square`，编译器给出警告：

```vlang warning
import geo.shapes;

func main() {
    println(shapes.square(2.0));
}
```
```text
shapes.square 在模块 shapes 中没有声明 pub
```

## 7.3 内置模块

`std`、`os`、`sys`、`net`、`tls`、`http`、`websocket`、`protobuf`、`testing` 内置在编译器中，不需要文件，直接 `import` 即可，见 [11. 标准库](11-stdlib.md)。在 `--freestanding` 模式下不能导入 `os`、`sys`、`net`、`tls`、`http`、`websocket`。

## 7.4 模块与编译

编译器一次读入主程序和它直接、间接导入的全部模块，作为一个整体做语义分析，并把每个模块编译成单独的目标文件以便增量编译（见 [12.6 增量编译](12-tools.md#126-增量编译)）。`-emit-interface` 输出各模块的依赖和 `pub` 签名。
