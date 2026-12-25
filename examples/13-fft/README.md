# 13-fft: complex numbers and the FFT

`struct Complex` overloads `+`, `-`, `*` (by another complex and by `f64`) and unary `-`. A naive O(n^2) DFT and a recursive radix-2 FFT are compared on 512 samples (max difference about 1e-11), then the FFT finds the 50 Hz and 120 Hz components hidden in a noisy signal.

```bash
vlangc -O2 main.vl -o fft && ./fft
```

`sin`, `cos` and `sqrt` come from libm through `extern "C"` because vLang has no math module yet. `PI` is declared as `const PI: f64`: without the type it would be an `f32` constant and the FFT would only agree with the DFT to about 1e-2.
