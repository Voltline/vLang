# 06-pipeline: concurrent log processing

```
generator --lines--> 4 parser workers --hits--> aggregator (main task)
```

20,000 synthetic log lines (2% malformed on purpose) go through bounded channels. A closer task closes the `hits` channel once every worker has finished, a monitor task prints progress every 5 ms with `select` over `std.after(5)` and a `cancel_token`, and the results are identical on every run.

```bash
vlangc -O2 main.vl -o pipe && ./pipe            # progress goes to stderr
```

Shows: `spawn`, bounded channels as backpressure, `for x in channel`, `close()`, `select`, `cancel_token`, a shared class whose fields are all `readonly atomic<i64>` / `readonly mutex<vector<string>>`, and a deterministic LCG in a `struct`.
