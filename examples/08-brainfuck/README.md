# 08-brainfuck: an interpreter

The source is first compiled to a list of `Ins` structs: runs of `+ - < >` are folded, `[-]` becomes a single `Clear`, and brackets are matched in advance. The tape is a `[30000]u8` value array.

```bash
vlangc run main.vl -- hello.bf
echo "Hello, vLang!" | vlangc run main.vl -- rot13.bf
BF_STATS=1 vlangc run main.vl -- hello.bf      # instruction and step counts
```

`rot13.bf` is the ROT13 example from the esolangs.org wiki (public domain). At end of input `,` leaves the cell unchanged, which is what that program expects.

Shows: an enum with an explicit `u8` underlying type, `match` on it, `os.File.read`, compile-then-run structure, wrapping `u8` arithmetic.
