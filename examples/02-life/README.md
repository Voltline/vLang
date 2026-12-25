# 02-life: Conway's Game of Life

A glider, a blinker and an R-pentomino on a 20x40 torus.

```bash
vlangc run main.vl                 # print generations 0, 10, 30
vlangc run main.vl -- --animate    # animate in the terminal
```

Shows: a two-dimensional value array `[20, 40]bool` indexed as `a[r, c]`, `struct` methods that update `this` in place, ANSI escapes with `\x1b`, `std.sleep_ms`.
