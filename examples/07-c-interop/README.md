# 07-c-interop: calling C

- `geom.h` / `geom.c`: a small C library (polygon area and perimeter).
- `geom.vl`: generated with `vlangc bindgen geom.h -o geom.vl`, then `pub` added with `tools/migrate_pub.py` (bindgen does not emit `pub` yet).
- `main.vl`: builds polygons through `rawptr<Polygon>` from `addr_of`, parses floats with libc `strtod`, formats with `snprintf`, and sorts points with libc `qsort` using a vLang function as the comparator.

```bash
sh build.sh       # clang -c geom.c, then vlangc main.vl geom.o -lm
```

Shows: `extern "C"` (including varargs), `unsafe`, `addr_of`, `rawptr<T>` casts and `read()`, `sizeof` agreeing with C's layout (`Polygon` is 1032 bytes in both), modules generated from C headers.
