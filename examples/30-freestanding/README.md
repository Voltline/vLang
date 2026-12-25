# 30-freestanding: a kernel-style module

`console.vl` is a text console that draws into a framebuffer of 16-bit cells (character plus VGA-style colour) owned by the host. It is compiled with `--freestanding --no-alloc`: no libc, no threads, and the compiler rejects anything that would allocate. It exports plain C functions (`console_init`, `console_write`, `console_write_int`, ...) with `export "C"`, works only through `rawptr<T>` and spans made from raw pointers, wraps long lines and scrolls.

`host.c` plays the machine: it owns the memory, calls the module, checks that `sizeof(Console)` agrees on both sides, and dumps the screen.

```bash
VLANG_DIR=/path/to/vLang sh build.sh
```

The object still needs the minimal runtime `libvlangrt-core.a` (reference counting and panics) at link time.

Note: vLang has no `\b` escape; an unknown escape silently becomes the letter itself, so `'\b'` is `'b'`. The first version of this example treated every `b` as a backspace.
