# 11-sudoku: solver

Bitmask constraints per row, column and box, plus "most constrained cell first" backtracking. `Board` is a value `struct`, so each guess works on a copy and undoing a guess is simply returning. Solves Arto Inkala's "hardest sudoku" in a few milliseconds and reports malformed puzzles with a reason.

```bash
vlangc -O2 main.vl -o sudoku && ./sudoku puzzles.txt
```

Shows: value semantics for backtracking, `u16` bit tricks, multiple return values `(Board, bool)`, input validation with errors.
