# 15-minishell: vsh

A minimal shell: runs programs, pipelines (`a | b | c`), `> file` redirection, double-quoted arguments, and the built-ins `cd`, `pwd`, `status`, `exit`. Ctrl-C is delivered to a channel by `os.signals`, so it interrupts the running command but not the shell.

```bash
vlangc run main.vl
vlangc run main.vl < script.input
```

Shows: `os.start` with `os.pipe` ends, closing the parent's copies of pipe ends so readers see EOF, `Process.wait`, `os.chdir`/`os.cwd`, `os.signals`.
