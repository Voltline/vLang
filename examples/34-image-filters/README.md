# 34-image-filters: blur, edges, dithering

Draws a grayscale test picture, then applies a 3x3 Gaussian blur, Sobel edge detection and Floyd-Steinberg dithering. Prints ASCII previews and, given a directory, writes each stage as a PGM file.

```bash
vlangc -O2 main.vl -o filters && ./filters /tmp/out
```

Shows: two-dimensional value arrays `[3, 3]int` as kernels passed by value (they have no literal form, so they are filled in loops), a class with clamped pixel access, `File.write_bytes` for binary output.
