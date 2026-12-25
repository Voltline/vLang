# vLang examples

Thirty-six small programs that exercise vLang (`vlangc` 0.4, written against commit `670fa0e`). Each directory has a `main.vl`, a README, and recorded input/output; `bash run_all.sh` builds every example and compares the output (40 checks, all passing on Ubuntu 24.04 with LLVM 18).

| # | Example | What it shows |
|---|---|---|
| 00 | [hello](00-hello) | the smallest program |
| 01 | [calc](01-calc) | lexer, Pratt parser, AST interfaces, errors as values, REPL |
| 02 | [life](02-life) | Game of Life on a `[H, W]bool` value array, struct methods |
| 03 | [mandelbrot](03-mandelbrot) | ASCII Mandelbrot, serial vs `spawn` + channel (3.6x on 4 cores) |
| 04 | [generics](04-generics) | `Heap<T>`, `LruCache<K, V>` with `weak` back links, generic sort |
| 05 | [adventure](05-adventure) | text adventure, payload enums, the cycle collector |
| 06 | [pipeline](06-pipeline) | 3-stage concurrent pipeline, backpressure, `select`, `cancel_token` |
| 07 | [c-interop](07-c-interop) | `bindgen`, a C library, `qsort` with a vLang comparator, `strtod` |
| 08 | [brainfuck](08-brainfuck) | an optimizing Brainfuck interpreter |
| 09 | [json](09-json) | JSON parser, pretty-printer, path queries, error subclasses |
| 10 | [maze](10-maze) | maze generation (DFS) and solving (BFS over `deque`) |
| 11 | [sudoku](11-sudoku) | bitmask backtracking on a value struct |
| 12 | [modules-and-tests](12-modules-and-tests) | multi-module program, `pub`, `vlangc test` |
| 13 | [fft](13-fft) | operator overloading on `Complex`, DFT vs FFT |
| 14 | [wordfreq](14-wordfreq) | CLI tool: flags, directory walk, sorting, aligned output |
| 15 | [minishell](15-minishell) | a shell: pipelines, redirection, signals |
| 16 | [bank](16-bank) | concurrent transfers with `mutex<T>`, `rwlock`, `once`, `atomic` |
| 17 | [huffman](17-huffman) | Huffman compression, byte spans, binary file format |
| 18 | [lisp](18-lisp) | a Lisp with closures and tail calls |
| 19 | [http-server](19-http-server) | HTTP/1.0 server on `net`, one task per connection |
| 20 | [raytracer](20-raytracer) | ray tracer, `@packed` BMP header, parallel rows |
| 21 | [bigint](21-bigint) | arbitrary-precision integers with operator overloading, digits of pi |
| 22 | [regex](22-regex) | Thompson-NFA regex engine and a grep tool, linear time |
| 23 | [minisql](23-minisql) | in-memory SQL: WHERE, GROUP BY, ORDER BY, aggregates |
| 24 | [bytecode-vm](24-bytecode-vm) | a toy language compiled to bytecode for a stack VM |
| 25 | [chess-perft](25-chess-perft) | chess move generation verified by perft to depth 4 |
| 26 | [graphs](26-graphs) | Dijkstra, Kruskal + union-find, topological sort, Tarjan SCC |
| 27 | [event-loop](27-event-loop) | epoll reactor with timerfd, eventfd and a socketpair |
| 28 | [kvstore](28-kvstore) | append-only log with CRC, crash recovery, compaction |
| 29 | [connect-four](29-connect-four) | bitboards, negamax with alpha-beta and a transposition table |
| 30 | [freestanding](30-freestanding) | `--freestanding --no-alloc` console module linked into C |
| 31 | [markdown](31-markdown) | Markdown subset to HTML |
| 32 | [reflection](32-reflection) | `fieldname`, `methodname` and `invoke` driving objects from a script |
| 33 | [utf8](33-utf8) | UTF-8 decoding, display width, CJK-aware line wrapping |
| 34 | [image-filters](34-image-filters) | Gaussian blur, Sobel edges, Floyd-Steinberg dithering, PGM output |
| 35 | [actors](35-actors) | actors with mailboxes and reply channels |

Some examples work around current compiler limitations; their READMEs say where.

## Running

From the repository root:

```bash
make all                              # vlangc, vlangfmt and the runtime libraries
export PATH=$PWD:$PATH
cd examples/01-calc && vlangc run main.vl < demo.input
bash examples/run_all.sh              # everything; needs clang for 07 and 30
```
