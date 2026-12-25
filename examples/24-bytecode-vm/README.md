# 24-bytecode-vm: a compiled toy language

`tiny` has functions, recursion, `let`, assignment, `if`/`else`, `while`, `return`, `print`, integer arithmetic and short-circuit `&&`/`||`. A single-pass recursive-descent compiler emits bytecode with back-patched jumps (calls to functions defined later are patched at the end), and a stack VM with call frames runs it at about 55 million instructions per second.

```bash
vlangc -O2 main.vl -o tiny
./tiny demo.tiny          # fib, gcd, primes below 2000, fib(25)
./tiny demo.tiny --dis    # disassembly (also in demo.dis)
```

Shows: an `enum Op : u8` instruction set, `match` with several patterns per case (`case Div, Mod`), struct instructions edited in place through `code[i].a = ...`, compile-time and run-time errors with line numbers.
