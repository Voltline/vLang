# 21-bigint: arbitrary-precision integers

`struct BigInt` stores base-10^9 limbs in a `vector<u32>` and overloads `+`, `-` (binary and unary), `*`, `/` and `%`, with `int` overloads for `*` and `/`. It computes 100!, Fibonacci(1000), the Mersenne prime 2^521 - 1, and 60 digits of pi with Machin's formula in fixed point, and checks `(x * y) / y == x` on 30-digit numbers.

```bash
vlangc -O2 main.vl -o big && ./big
```

Shows: several overloads of one operator chosen by argument type, value structs that contain a reference (`vector`, so copies share limbs: functions build new vectors rather than editing in place), `f"{x:09}"` zero padding, errors from `parse`.
