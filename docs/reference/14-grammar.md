# 14. 语法摘要

下面用 EBNF 概括 vLang 的语法：`{ x }` 表示零次或多次，`[ x ]` 表示可选，`"..."` 是字面的记号。精确的定义以 [src/parser.y](../../src/parser.y) 为准；类型规则、名字查找等语义限制见前面各章。

## 14.1 文件与顶层声明

```ebnf
file            = { top_item } ;
top_item        = "import" dotted_name [ "as" IDENT ] ";"          (* as 不是关键字 *)
                | [ "pub" ] declaration
                | top_at_if ;
declaration     = "const" IDENT [ ":" type ] "=" expr ";"
                | enum_decl | class_decl | struct_decl | union_decl | interface_decl
                | extern_decl | func_decl ;
dotted_name     = IDENT { "." IDENT } ;

top_at_if       = "@if" "(" cond ")" "{" { top_item } "}"
                  [ "else" ( "{" { top_item } "}" | top_at_if ) ] ;
cond            = cond_term { ( "&&" | "||" ) cond_term } ;
cond_term       = [ "!" ] ( IDENT [ ( "==" | "!=" ) STRING ] | "(" cond ")" ) ;
```

## 14.2 函数

```ebnf
func_decl       = { "@section" "(" STRING ")" | "@link_name" "(" STRING ")" | "export" STRING
                  | "@target_feature" "(" STRING { "," STRING } ")" | "@dispatch" "(" STRING { "," STRING } ")" }
                  [ "async" ] "func" IDENT [ type_params ] "(" [ params ] ")" [ "->" return_type ] block ;
extern_decl     = [ "@link_name" "(" STRING ")" ]
                  "extern" STRING "func" IDENT "(" [ params [ "," "..." ] ] ")" [ "->" return_type ] ";" ;
params          = param { "," param } ;
param           = IDENT ":" type [ "=" expr ] ;                  (* 默认值：编译期常量 *)
return_type     = type | "(" type { "," type } ")" ;
type_params     = "<" type_param { "," type_param } ">" ;
type_param      = IDENT [ ":" type ] ;
block           = "{" { stmt } "}" ;
```

## 14.3 自定义类型

```ebnf
class_decl      = "class" IDENT [ type_params ] [ "extends" type ] [ "implements" type { "," type } ]
                  "{" { member } "}" ;
struct_decl     = { "@packed" | "@align" "(" INT ")" }
                  "struct" IDENT [ type_params ] [ "implements" type { "," type } ] "{" { member } "}" ;
union_decl      = [ "@align" "(" INT ")" ] "union" IDENT "{" { field ";" } "}" ;
member          = field ";"
                | [ "override" ] "func" member_name "(" [ params ] ")" [ "->" return_type ] block
                | [ "override" ] "operator" op_symbol "(" [ params ] ")" [ "->" return_type ] block
                | IDENT "(" [ params ] ")" block                  (* 构造函数 *)
                | "~" IDENT "(" ")" block ;                       (* 析构函数 *)
field           = "let" member_name ":" type ;
op_symbol       = "+" | "-" | "*" | "/" | "%" | "[" "]" | "[" "]" "=" ;
interface_decl  = "interface" IDENT "{" { "func" member_name "(" [ params ] ")" [ "->" return_type ] ";" } "}" ;
enum_decl       = "enum" IDENT [ ":" type ] "{" variant { "," variant } [ "," ] "}" ;
variant         = IDENT [ "=" expr ]
                | IDENT "(" field_spec { "," field_spec } [ "," ] ")" ;
field_spec      = IDENT ":" type ;
```

`member_name` 是标识符或关键字（`const let func if return this nil true false try super export readonly while for else break continue` 除外），见 [1.3](01-lexical.md#13-关键字)。

## 14.4 语句

```ebnf
stmt            = simple ";"
                | if_stmt | while_stmt | for_stmt | for_in_stmt
                | match_stmt | select_stmt
                | "spawn" [ "(" named_args ")" ] block | "unsafe" block | "defer" block   (* on: 执行器，qos: 类别 *)
                | stmt_at_if
                | "async" [ "(" named_args ")" ] block                 (* 启动 async 块，不等它 *)
                | [ "async" ] "func" IDENT "(" [ params ] ")" [ "->" return_type ] block ;   (* 嵌套函数 *)
simple          = "let" names [ ":" type ] [ "=" expr_list ]
                | ( "const" | "readonly" ) IDENT [ ":" type ] "=" expr
                | targets "=" expr_list
                | target compound_op expr
                | "return" [ expr_list ]
                | "break" | "continue"
                | "defer" simple
                | "asm" "(" STRING [ "," STRING { "," expr } ] ")"
                | expr ;                                  (* 只能是调用、try、new、invoke *)
names           = IDENT { "," IDENT } ;
targets         = target { "," target } ;
compound_op     = "+=" | "-=" | "*=" | "/=" | "%=" | "&=" | "|=" | "^=" | "<<=" | ">>=" ;
if_stmt         = "if" "(" expr ")" block [ "else" ( block | if_stmt ) ] ;
while_stmt      = "while" "(" expr ")" block ;
for_stmt        = "for" "(" simple ";" expr ";" simple ")" block ;
for_in_stmt     = "for" IDENT "in" expr block
                | "for" "(" IDENT "," IDENT ")" "in" "simd" "<" type ">" "." "steps" "(" expr ")" block ;
match_stmt      = "match" expr "{" { "case" pattern { "," pattern } block } [ "default" block ] "}" ;
pattern         = expr                                    (* 常量或枚举成员 *)
                | IDENT "(" IDENT { "," IDENT } ")" ;     (* 变体解构，IDENT 可以是 _ *)
select_stmt     = "select" "{" { select_case } "}" ;
select_case     = "case" [ IDENT "=" ] expr "." "recv" "(" ")" block
                | "case" expr "." "send" "(" expr ")" block
                | "default" block ;
stmt_at_if      = "@if" "(" cond ")" block [ "else" ( block | stmt_at_if ) ] ;
```

## 14.5 表达式

```ebnf
expr            = expr binop expr | unop expr | postfix ;
binop           = "||" | "&&" | "==" | "!=" | "<" | "<=" | ">" | ">="
                | "|" | "^" | "&" | "<<" | ">>" | "+" | "-" | "*" | "/" | "%" ;
unop            = "!" | "-" | "+" | "~" | "try" | "await" ;
postfix         = primary { call | "[" expr { "," expr } "]" | "." member_name [ "<" types ">" ] } ;
call            = "(" [ args [ "," named_args ] | named_args ] ")" [ trailing ] ;
trailing        = "func" "(" [ params ] ")" [ "->" return_type ] block ;   (* 尾随闭包：最后一个参数 *)
primary         = literal | IDENT [ "<" types ">" ] | "this" | "super" | "nil" | "(" expr ")"
                | "new" type [ "(" [ args ] ")" ]
                | type_name "(" [ args | named_args ] ")"         (* 转换、struct、容器 *)
                | "[" [ expr { "," expr } [ "," ] ] "]"            (* vector 字面量 *)
                | "func" "(" [ params ] ")" [ "->" return_type ] block
                | "job" block                                      (* 只执行一次的任务；job 紧跟 { 时才是关键字 *)
                | "spawn" [ "(" named_args ")" ] "->" type block   (* 得到 task<T> *)
                | "async" [ "(" named_args ")" ] "->" type block   (* 得到 task<T>，里面可以 await *)
                | ( "sizeof" | "alignof" ) "(" type ")" | "offsetof" "(" type "," IDENT ")"
                | ( "typename" | "fieldcount" | "methodcount" ) "(" expr ")"
                | ( "fieldname" | "methodname" ) "(" expr "," expr ")"
                | "invoke" "(" expr "," expr { "," expr } ")" ;
args            = expr { "," expr } ;
named_args      = IDENT ":" expr { "," IDENT ":" expr } [ "," ] ;
literal         = INT | FLOAT | CHAR | STRING | FSTRING | "true" | "false" ;
```

运算符的优先级与结合性见 [3.1](03-expressions.md#31-运算符优先级)。

## 14.6 类型

```ebnf
type            = scalar | "string" | "void"
                | dotted_name [ "<" types ">" ]                 (* 类、struct、枚举、接口，可带模块前缀 *)
                | "[" INT { "," INT } "]" type                  (* 定长数组 *)
                | "vector" "<" type ">" | "deque" "<" type ">" | "queue" "<" type ">"
                | "map" "<" type "," type ">"
                | "simd" "<" type [ "," INT ] ">"                (* 不写 INT 是可伸缩向量 simd<T> *)
                | "channel" "<" type [ "," INT ] ">"
                | "span" "<" [ "readonly" ] type ">"
                | "rawptr" "<" type ">"
                | ( "atomic" | "mutex" | "rwlock" ) [ "<" type ">" ] | "condvar" | "once" | "cancel_token"
                | "weak" type
                | "func" "(" [ types ] ")" [ "->" return_type ]
                | ( "const" | "readonly" ) type | type ( "const" | "readonly" ) ;
types           = type { "," type } ;
scalar          = "int" | "i8" | "i16" | "i32" | "i64" | "isize"
                | "u8" | "u16" | "u32" | "u64" | "usize" | "byte" | "bool"
                | "float" | "f32" | "f64" ;
```

`const`/`readonly` 只能修饰变量、参数和字段的类型，以及 `span<readonly T>` 的元素类型。
