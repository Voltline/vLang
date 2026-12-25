# 12-modules-and-tests: a multi-module program with unit tests

- `inv/store.vl`: module `inv.store` with `pub` types, a `StoreError extends error` whose `kind()` reports a `Problem` enum, and CSV save/load through `os`.
- `inv/store_test.vl`: five `func test_*() -> error` functions using the `testing` module.
- `main.vl`: a command interpreter over the store that persists between runs.

```bash
vlangc run main.vl -- inventory.csv < commands.input
vlangc test inv -I .
```

The `-I .` is needed because the test lives inside `inv/` and imports `inv.store` by its full name.

Shows: `import a.b`, `pub`, error kinds across modules, structs in maps (read, modify, write back), `vlangc test`.
