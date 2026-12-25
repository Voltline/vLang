# 16-bank: concurrent transfers

Eight tasks move random amounts between 16 accounts for 300 ms. Each account has its own `mutex<i64>`, locks are taken in id order so transfers cannot deadlock, and an auditor freezes all transfers through an `rwlock` to check that the total never changes.

```bash
vlangc -O2 main.vl -o bank && ./bank
```

Shows: `mutex<T>` with `get`/`set`, `rwlock` shared and exclusive sides, `once`, `atomic<i64>`, `cancel_token.cancel_after`, `defer` for unlocking, and the compiler's sharing rules: the accounts live in a `readonly [16]Account` array because a `readonly vector<Account>` field is rejected by `spawn`. Workers pause briefly every 100 transfers because the rwlock prefers readers and would otherwise starve the auditor.
