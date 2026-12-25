# 20-raytracer: spheres, shadows, reflections

Renders four spheres over a checkered floor with hard shadows and up to four reflection bounces, rows split across tasks, and writes a 24-bit BMP.

```bash
vlangc -O2 main.vl -o rt && ./rt scene.bmp 4
```

The BMP header is a `@packed struct` with exactly the 54-byte on-disk layout; it is copied into the file byte-for-byte with `rawptr<u8>(addr_of(hdr)).as_span(...)`. Each task receives its own copy of the `Scene` value; rows come back as immutable `string`s, so no task can change a row after handing it over. Rendering with 1 task and with 4 gives byte-identical files.

Shows: operator overloading on `struct Vec` (two `*` overloads), `@packed`, `unsafe` byte copies, `span.copy_from`, BMP row padding.
