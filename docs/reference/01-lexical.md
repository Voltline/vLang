# 1. 词法结构

## 1.1 源文件与注释

源文件的扩展名是 `.vl`，编码为 UTF-8。注释有两种：

- `// ...` 到行尾为止；
- `/* ... */` 可以跨行，不能嵌套，到文件末尾还没有闭合是词法错误。

空白（空格、制表符、换行）只用来分隔词法单元，没有其他含义。语句以分号结尾，见 [4.1 语句与分号](04-statements.md#41-语句与分号)。

## 1.2 标识符

标识符由字母、数字和下划线组成，不能以数字开头，区分大小写：`count`、`_tmp`、`Point3D`。单独的 `_` 用于丢弃值（见 [4.2 变量声明](04-statements.md#42-变量声明)）。

## 1.3 关键字

下列单词是保留的，不能用作变量、参数、函数或类型的名字：

| 分类 | 关键字 |
|---|---|
| 声明 | `func` `let` `const` `readonly` `class` `struct` `union` `enum` `interface` `extends` `implements` `operator` `override` `import` `pub` `extern` `export` |
| 控制流 | `if` `else` `while` `for` `in` `break` `continue` `return` `match` `case` `default` `select` `defer` `try` |
| 并发与底层 | `spawn` `await` `unsafe` `asm`，紧跟 `{` 的 `job`，以及紧跟 `func`、`{`、`(` 或 `->` 的 `async` |
| 对象 | `this` `super` `new` `delete` `weak` `nil` `true` `false` |
| 类型 | `int` `i8` `i16` `i32` `i64` `isize` `u8` `u16` `u32` `u64` `usize` `float` `f32` `f64` `bool` `byte` `void` `string` |
| 编译期与反射 | `sizeof` `alignof` `offsetof` `typename` `fieldcount` `methodcount` `fieldname` `methodname` `invoke` |
| 属性 | `@if` `@packed` `@align` `@section` `@link_name` `@target_feature` |

`delete` 只是为了给出迁移提示而保留（见 [13. 迁移](13-migration.md)）。

下面这些内置类型名**不是**关键字，只有在类型位置上、或者后面紧跟 `<...>` 时才被当作类型：`vector` `map` `deque` `queue` `channel` `span` `rawptr` `atomic` `mutex` `rwlock` `condvar` `once` `cancel_token`。所以 `let map = 3;` 和方法 `v.span()` 都是合法的。

**成员名可以使用关键字。** 字段名、方法名、接口方法名和命名实参只出现在 `.`、`let`、`func` 之后或 `名字:` 的位置，所以可以使用大多数关键字，例如 `rect.union(other)`、`msg.int()`。例外是 `const let func if return this nil true false try super export readonly while for else break continue`，它们在这些位置也有语法含义。

```vlang
struct Range {
    let int: int;
    let union: int;
}

func main() {
    let map = 3;
    let r = Range(int: 1, union: 2);
    println(map, r.int + r.union);
}
```
```text
3 3
```

## 1.4 整数字面量

| 形式 | 例子 |
|---|---|
| 十进制 | `0` `42` `1_000_000` |
| 十六进制 | `0xff` `0xDEAD_BEEF` |
| 二进制 | `0b1010_0110` |
| 八进制 | `0o755` |

下划线可以出现在数字之间，只为易读，没有其他含义。整数字面量的类型是 `int`（32 位）；超出 32 位范围的字面量是 `i64`。字面量赋给其他整数类型的变量时按该类型存放，见 [2.2 数值转换](02-types.md#22-数值转换)。

数字后面直接跟字母是错误，例如 `10px`、`1e`（科学计数法的指数部分之后必须有数字）。

## 1.5 浮点字面量

`3.14`、`0.5`、`.25`、`1.` 以及科学计数法 `1e5`、`1.5e-3`、`2E+10`、`.5e2`、`1.e-2` 都是浮点字面量。浮点字面量不支持下划线。浮点字面量的类型是 `float`（32 位）；赋给 `f64` 变量时按 64 位精度保存，不会先截成 32 位。

```vlang
func main() {
    let a = 0.1;
    let b: f64 = 0.1;
    let c: f64 = 1.5e-3;
    println(typename(a), sizeof(f64), f"{b:.17f}", f"{c:.4f}");
    println(0xff, 0b101, 0o17, 1_000_000, .5, 3., 1e2);
}
```
```text
float 8 0.10000000000000001 0.0015
255 5 15 1000000 0.500000 3.000000 100.000000
```

## 1.6 字节字面量

单引号里写一个字节，类型为 `byte`：`'a'`、`'\n'`、`'\x1b'`、`'\0'`。单引号里不能放多字节的 UTF-8 字符，这种情况请使用字符串。

## 1.7 字符串字面量

双引号括起来：`""`、`"hello\n"`。字符串和字节字面量支持这些转义：

| 转义 | 含义 |
|---|---|
| `\n` `\t` `\r` | 换行、制表、回车 |
| `\a` `\b` `\f` `\v` | 响铃、退格、换页、垂直制表 |
| `\0` | 零字节 |
| `\\` `\"` `\'` | 反斜杠、双引号、单引号 |
| `\xHH` | 十六进制表示的一个字节（正好两位） |

不认识的转义（如 `\q`）是词法错误。

**f 字符串**以 `f"` 开头，`{表达式}` 的值会被插入文字中，`{表达式:格式}` 可以指定宽度、精度、进制等，`{{` 和 `}}` 表示花括号本身。格式的写法见 [11.3 字符串格式化](11-stdlib.md#113-字符串格式化)。

```vlang
func main() {
    let name = "vLang";
    let n = 7;
    println(f"{name} has {n * 6} {{braces}} and a tab:\tx");
    println("bytes:", 'A', '\x41', "\x41BC".len());
}
```
```text
vLang has 42 {braces} and a tab:	x
bytes: 65 65 3
```

## 1.8 运算符与分隔符

| 类别 | 记号 |
|---|---|
| 算术 | `+` `-` `*` `/` `%` |
| 位运算 | `&` `\|` `^` `~` `<<` `>>` |
| 比较 | `==` `!=` `<` `<=` `>` `>=` |
| 逻辑 | `&&` `\|\|` `!` |
| 赋值 | `=` `+=` `-=` `*=` `/=` `%=` `&=` `\|=` `^=` `<<=` `>>=` |
| 其他 | `.` `,` `;` `:` `->` `...` `(` `)` `[` `]` `{` `}` `<` `>` |

优先级见 [3.1 运算符优先级](03-expressions.md#31-运算符优先级)。vLang 没有 `++`、`--` 和三目运算符 `?:`。
