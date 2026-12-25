# 05-adventure: text adventure

Five rooms, a key, a locked door and a treasury. Commands: `go <dir>` (or `n`/`s`/`e`/`w`/`up`/`down`), `take`, `drop`, `use`, `look`, `inv`, `help`, `quit`.

```bash
vlangc run main.vl                       # play
vlangc run main.vl < walkthrough.input   # scripted solution
```

The rooms hold strong references to each other in both directions, which reference counting alone cannot free. At the end the program drops the world and calls `collect_cycles()`, which reclaims it.

Shows: `enum Command` with payloads parsed from text, `match` on strings with several patterns per `case`, classes holding `map<string, Room>`, the cycle collector, `os.stdin().is_terminal()`.
