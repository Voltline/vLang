# 29-connect-four: bitboards and alpha-beta search

The board is two `u64` bitboards (7 bits per column). Four-in-a-row is four shifts and ands, and the open threats used by the evaluation come from Pascal Pons' bit trick. The engine is negamax with alpha-beta pruning, centre-first move ordering and a transposition table in a `map<u64, int>`. By default a depth-10 engine plays a depth-6 one; `play` lets you play X.

```bash
vlangc -O2 main.vl -o c4
./c4          # engine vs engine
./c4 play     # you against the engine
```

Shows: `u64` shifts, a value struct whose methods change it in place (`play`) or work on a copy (`wins_with` copies `this`), fixed `[7]int` and `[4]u64` tables.
