# 27-event-loop: epoll reactor (Linux)

A single-threaded event loop over `sys.epoll_*` with one handler closure per file descriptor, the way a display server or daemon is built on vOS:

- a `timerfd` ticks every 10 ms;
- a worker task signals finished background jobs through an `eventfd` (one read returns how many finished);
- a second worker sends length-prefixed messages over a `socketpair`, which the loop reassembles across reads;
- after 20 ticks the loop cancels the workers and stops.

```bash
vlangc run main.vl
```

Shows: `import sys`, `[16]sys.EpollEvent` arrays passed as spans, `span.read_u64`/`write_u64`, closures stored in `map<int, func(u32) -> error>`, `defer { let _ = sys.close(fd); }`, `cancel_token`.
