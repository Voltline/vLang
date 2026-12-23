# vLang (`vlangc`)

**vLang** (`.vl`) is a modern, LLVM-backed systems and userland programming language evolved from [L25-Compiler](https://github.com/Voltline/L25-Compiler), co-designed as the first-party userland language for [vOS](https://github.com/Voltline/vOS) (RV64).

## Key Features

- **Clean Modern Syntax**:
  - Free top-level declarations (`import`, `enum`, `class`, `extern func`, `func`, `func main() -> int`) without requiring a wrapper `program` block (legacy `program Name { ... main { ... } }` remains supported).
  - No trailing semicolons after block statements (`if`, `else if`, `while`, `for`, `spawn`, `select`).
  - `else if` chains, `break` / `continue`, compound assignments (`+=`, `-=`, `*=`, `/=`), and `//` + `/* ... */` comments.
- **Static Typing & Inference**:
  - Built-in scalar types: `int` (`i32`), `i64`/`long`, `bool` (`i1`), `byte`/`char` (`i8`), `float` (`f32`), `void`, `string`, pointers (`*T`), arrays, classes, enums, and generic containers (`vector<T>`, `map<K, V>`, `deque<T>`, `queue<T>`, `channel<T>`).
  - Automatic right-hand-side type inference for `let x = expr;`.
- **C FFI (`extern func`)**:
  - Declare and call native C / `musl` / OS functions directly (e.g., `extern func puts(s: string) -> int;`), with automatic `string` to `const char*` bridging.
- **Built-in System Runtime (`import os;`)**:
  - Command-line arguments (`os.argc()`, `os.argv(i)`), environment variables (`os.getenv(key)`), process control (`os.getpid()`, `os.spawn(path)`), working directory (`os.getcwd()`, `os.chdir(path)`), and file/directory I/O (`os.read_file`, `os.write_file`, `os.append_file`, `os.exists`, `os.is_dir`, `os.file_size`, `os.mkdir`, `os.remove`, `os.rename`, `os.list_dir`).
- **Cross-Compilation via LLVM**:
  - Supports LLVM 18–23 and `--target <triple>` (e.g., `--target riscv64-unknown-linux-musl -emit-ir`) for targeting `vOS` and other platforms.

## Example (`hello.vl`)

```vlang
import os;

extern func puts(s: string) -> int;
extern func getpid() -> int;

func sum_even(limit: int) -> i64 {
    let acc: i64 = 0;
    let i = 0;
    while (i < limit) {
        i += 1;
        if (i % 2 != 0) {
            continue;
        }
        acc += i;
    }
    return acc;
}

func main() -> int {
    puts("Hello from vLang!");
    let cwd = os.getcwd();
    printf("pid=%d cwd=%s even_sum=%d\n", getpid(), cwd, sum_even(10));
    return 0;
}
```

## Build

Requires `flex`, `bison`, and LLVM (18–23, e.g., Homebrew `llvm` on macOS or `llvm-18` on Linux):

```bash
make vlangc        # Build the vlangc compiler
make libl25rt.a    # Build the host runtime library
```

### Cross-Compiling for vOS (RV64)

```bash
./vlangc app.vl --target riscv64-unknown-linux-musl -emit-ir -o app.ll
```

Or use `toolchain/vlang-vos app.vl -o app.elf` from the sibling [vOS](https://github.com/Voltline/vOS) repository.

## License

MIT License.
