# 10-maze: generate and solve

Generates a perfect maze with an iterative depth-first search (explicit stack, no recursion), then finds the shortest path from the top-left to the bottom-right corner with breadth-first search over a `deque<Cell>`.

```bash
vlangc run main.vl -- [seed] [width<=40] [height<=20]
```

Shows: `deque`, functions returning fixed arrays (`[4]Cell`), bit flags in `vector<u8>` with `&=` and `~`, a xorshift RNG in a `struct`.
