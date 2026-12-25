# 09-json: parser, pretty-printer and path queries

```bash
vlangc run main.vl -- data.json                     # pretty-print
vlangc run main.vl -- data.json 'servers[1].name'   # query
vlangc run main.vl -- broken.json                   # broken.json:1:13: unexpected character ','
```

A recursive-descent parser over a class-based `Json` value (enums cannot contain themselves, classes can). Objects keep their keys in source order. Syntax errors are a subclass `SyntaxError extends error` with `line` and `col` fields.

Shows: error subclasses with `super(...)`, `try` through deep recursion, string escapes, `match` on an enum that returns from every branch, number parsing with exponents.
