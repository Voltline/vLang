# 18-lisp: a small Lisp interpreter

Integers, symbols, strings, booleans, lists, `quote`/`'`, `define` (also the `(define (f x) ...)` form), `set!`, `lambda` with closures, `if`, `cond`, `let`, `begin`, and the built-ins `+ - * quotient remainder < > = car cdr cons list null? display`.

```bash
vlangc -O2 main.vl -o lisp && ./lisp demo.lisp
./lisp                    # REPL
```

`eval` turns tail calls into a loop, so a Lisp loop 100,000 iterations deep runs in constant native stack. Environments point at their parents and lambdas at their environments, so recursive definitions form reference cycles; the cycle collector reclaims them at exit (`LISP_STATS=1` prints how many objects).

Shows: anonymous functions stored as `func(vector<Value>) -> (Value, error)` fields, `try` inside closures, class-based dynamic values, tail-call elimination by hand.
