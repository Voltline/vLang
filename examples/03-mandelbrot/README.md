# 03-mandelbrot: serial vs parallel rendering

Renders the Mandelbrot set as ASCII art twice, once on one task and once on N tasks, checks that both images are identical, and prints both timings to stderr (about 3.6x faster with 4 tasks on 4 cores).

```bash
vlangc -O2 main.vl -o mandel && ./mandel 4
```

Shows: `spawn`, a buffered `channel<Row>` carrying a `struct` with a `string` field, `std.clock_ms`, `-O2`.
