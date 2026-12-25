# 25-chess-perft: chess move generation

Generates legal chess moves (castling, en passant, promotion, pins and checks) on a 0x88 board and verifies them with perft, the standard test that counts every move sequence to a given depth. All five reference positions match the published counts to depth 4 (7 million positions, about 2 seconds).

```bash
vlangc -O2 main.vl -o perft && ./perft 4
```

The position is a value struct (`[128]i8` board plus state), so making a move copies the position and changes the copy; undoing is just dropping it.

Two things this example found:
- A compiler bug: `for t in [QUEEN, ROOK, BISHOP, KNIGHT]`, where the first element is a `const`, made `t` read as 0, so promotions were silently lost and two positions gave wrong counts. The code declares the array with an explicit element type to work around it.
- Performance: list literals such as `[1, -1, 16, -16]` allocate a vector each time they run. Moving the direction tables into fixed arrays made perft about 5x faster.
