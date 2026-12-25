# 01-calc: expression calculator

An interactive calculator with variables (`r = 2.5`), `ans`, `pi`, and the functions `sqrt`, `max`, `avg`.

```bash
vlangc run main.vl            # REPL
vlangc run main.vl < demo.input
```

Pipeline: a lexer produces `vector<Tok>` (an enum with payloads), a Pratt parser builds an AST of classes that implement `interface Expr`, and evaluation returns `(f64, error)` at every node, so `try` carries a division by zero or an unknown name straight back to the prompt.

Shows: payload enums and `match` (including on `byte` literals), interfaces as value types, errors as values with `try`, `map<string, f64>`, hand-written float parsing (there is no built-in one).
