# vLang (`vlangc`)

**vLang** (`.vl`) is a modern, LLVM-backed systems and userland programming language evolved from [L25-Compiler](https://github.com/Voltline/L25-Compiler), co-designed as the first-party userland language for [vOS](https://github.com/Voltline/vOS) (RV64).

- **Documentation**: [Language Reference (中文)](docs/reference/README.md) · [Standard Library](docs/reference/11-stdlib.md) · [ABI v1](docs/abi.md) · [Memory Model](docs/memory-model.md) · [Roadmap](docs/roadmap.md)

This README is an overview. The [language reference](docs/reference/README.md) is the complete, tested description of the language: every example in it is compiled and run by `test.sh`.

## Key Features

- **Clean Modern Syntax**:
  - Files consist of top-level declarations (`import`, `enum`, `class`, `func`); the program starts at `func main()`.
  - One way to print: `print`, `println`, and their stderr counterparts `eprint` and `eprintln`; formatting uses f-strings.
  - List literals (`["ls", "-l"]`) and `for x in list`.
  - No trailing semicolons after block statements (`if`, `else if`, `while`, `for`, `spawn`, `select`).
  - `else if` chains, `break` / `continue`, compound assignments (`+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`), and `//` + `/* ... */` comments.
  - Bitwise operators (`&`, `|`, `^`, `~`, `<<`, `>>`), and comparisons usable as values (`let ok = a > 1;`).
  - Functions, classes, and methods may be used before they are declared, within and across files.
- **Errors as Values**: multiple return values, a built-in `error` type, `try` to propagate, and block-scoped `defer`.
- **Functions as Values**: `func(int) -> int` types and anonymous functions that capture by value.
- **Concurrency**: `spawn`, channels and `select`, plus `atomic<T>`, `mutex<T>`, `rwlock<T>`, `condvar`, `once` and cancellation tokens; the compiler rejects sharing unsynchronized mutable data between tasks.
- **Inheritance**: single inheritance with `extends`, mandatory `override`, and `super`.
- **Generics and Interfaces**: generic functions, classes and structs (monomorphized), `interface` with `implements`, constraints (`<T: Shape>`), dynamic dispatch through interface types, and operator overloading for arithmetic and subscripts.
- **Multiple Files**: `import net.http;` loads `net/http.vl`.
- **Static Typing & Inference**:
  - Sized integers (`i8`…`i64`, `u8`…`u64`, `isize`, `usize`; `int` is `i32`, `byte` is `u8`), `f32`/`f64` (`float` is `f32`), `bool`, `string`, fixed arrays `[N]T`, value `struct`/`union`, enums with payloads and `match`, classes (always references), `weak T`, borrowed views `span<T>`, and containers (`vector<T>`, `map<K, V>`, `deque<T>`, `queue<T>`, `channel<T>`).
  - Automatic right-hand-side type inference for `let x = expr;`.
- **Operating System Access (`import os;`)**: files, directories, processes, pipes, signals, and terminal control, with failures reported as `error` values.
- **C FFI**: call C libraries with `extern "C" func` declarations.
- **Cross-Compilation via LLVM**:
  - Supports LLVM 18–23 and `--target <triple>` (e.g., `--target riscv64-unknown-linux-musl -emit-ir`) for targeting `vOS` and other platforms.

## Example (`hello.vl`)

```vlang
import os;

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

func main() {
    println("Hello from vLang!");
    println(f"pid={os.pid()} args={os.args().len()} even_sum={sum_even(10)}");
}
```

## A Short Tour

Each part links to the chapter of the [language reference](docs/reference/README.md) that describes it completely.

**Errors are values** ([functions and errors](docs/reference/05-functions.md)). A function that can fail returns `error` last; `try` passes a failure to the caller, and `defer` runs when the block is left.

```vlang
import os;

func line_count(path: string) -> (int, error) {
    let text = try os.read_file(path);
    let count = 0;
    for c in text {
        if (c == '\n') { count += 1; }
    }
    return count, nil;
}

func main() -> int {
    let n, err = line_count("notes.txt");
    if (err != nil) { eprintln(err); return 1; }
    println(f"{n} lines");
    return 0;
}
```

**Types** ([types](docs/reference/02-types.md), [user-defined types](docs/reference/06-user-types.md)). Classes are reference-counted objects with single inheritance; structs, unions, arrays and enums are values with C layout; generics are monomorphized and constrained by interfaces; arithmetic and subscript operators can be overloaded.

```vlang
interface Shape { func area() -> f64; }

struct Rect implements Shape {
    let w: f64;
    let h: f64;
    func area() -> f64 { return this.w * this.h; }
}

enum Token { Number(value: i64), Word(text: string), End }

func total<T: Shape>(items: vector<T>) -> f64 {
    let sum = 0.0;
    for s in items { sum += s.area(); }
    return sum;
}

func main() {
    println(total([Rect(w: 2.0, h: 3.0), Rect(w: 1.0, h: 1.0)]));
    match Token.Word(text: "hi") {
        case Number(v) { println(v); }
        case Word(w) { println(w); }
        case End { println("end"); }
    }
}
```

**Memory** ([memory model](docs/reference/08-memory.md)). No manual freeing and no tracing GC pauses: objects are released, and their destructors run, as soon as the last reference goes away. `weak T` breaks back references, and a cycle collector reclaims the remaining cycles.

**Concurrency** ([concurrency](docs/reference/09-concurrency.md)). `spawn { ... }` runs a task on a thread; tasks talk over `channel<T>` and `select`, or share state through `mutex<T>`, `rwlock<T>`, `atomic<T>`, `condvar`, `once` and `cancel_token`. The compiler refuses to share unsynchronized mutable data between tasks.

```vlang
func main() {
    let results = channel<int>(4);
    for (let i = 1; i <= 4; i += 1) {
        spawn { results.send(i * i); }
    }
    let sum = 0;
    for (let k = 0; k < 4; k += 1) { sum += results.recv(); }
    println(sum);    // 30
}
```

**Systems programming** ([unsafe and C](docs/reference/10-unsafe-ffi.md), [standard library](docs/reference/11-stdlib.md)). `extern "C"` and `export "C"` functions, `rawptr<T>`, `addr_of`, inline `asm`, volatile access inside `unsafe { }`, `--freestanding` and `--no-alloc` for kernels and drivers. The `os` module covers files, processes, signals and terminals; `sys` covers file descriptors, `mmap`, `poll`/`epoll`, `eventfd`, `timerfd` and Unix sockets with descriptor passing. Networking: `net` (TCP), `tls` (TLS 1.2/1.3 over OpenSSL), `http` (HTTP/1.1 client), `websocket` (ws:// and wss:// clients) and `protobuf` (the binary format; `make protoc-gen-vlang` builds a protoc plugin that generates vLang classes from `.proto` files).

**Modules** ([modules](docs/reference/07-modules.md)). `import net.http;` loads `net/http.vl`; only `pub` declarations are visible outside a module.

## Build

Requires `flex`, `bison`, and LLVM (18–23, e.g., Homebrew `llvm` on macOS, or `flex bison clang-18 llvm-18-dev` on Ubuntu/Debian):

```bash
make vlangc        # Build the vlangc compiler
make libvlangrt.a  # Build the host runtime library
make test          # Compile all cases in test/; run those with a .expected file
```

### Cross-Compiling for vOS (RV64)

```bash
./vlangc app.vl --target riscv64-unknown-linux-musl -emit-ir -o app.ll
```

Or use `toolchain/vlang-vos app.vl -o app.elf` from the sibling [vOS](https://github.com/Voltline/vOS) repository.

### Tools

- `vlangc run app.vl -- args` compiles to a temporary file and runs it.
- `vlangc test [dir...]` runs every `func test_name() -> error` in `*_test.vl` files, each in its own process; the built-in `testing` module provides `expect`, `equal`, `ok` and `fail`.
- `vlangfmt [-w | -l | --check] [files or dirs]` formats code while keeping your line breaks and comments; it refuses to write anything that would change the tokens.
- `vlangc -g` emits DWARF, so gdb (also on vOS) and lldb can break on vLang functions and lines and show locals and fields.
- Linking an executable caches one object file per source module (in `~/.cache/vlang`, `$VLANG_CACHE` or `--cache-dir`) and recompiles only modules whose code changed. `-emit-interface` prints each module's imports and `pub` signatures as JSON.
- `vlangc bindgen header.h -o bindings.vl` generates declarations from a C header.

See [tools](docs/reference/12-tools.md) for all options.

## Editor Support

`editors/vim` is a Vim plugin for `.vl` files: filetype detection, syntax highlighting (including `f"..."` interpolation), indentation, and comment settings. Add it to the runtime path, for example in `~/.vimrc`:

```vim
set runtimepath+=/path/to/vLang/editors/vim
filetype plugin indent on
syntax on
```

vOS ships it with its built-in Vim.

`editors/vscode` is a VS Code extension for `.vl` and `.vsl` files: syntax highlighting, brackets and comments, snippets, formatting with `vlangfmt`, the commands *vLang: Run Current File* and *vLang: Test Current File*, and the language server below. Install it from a checkout:

```sh
cd editors/vscode
./install.sh            # package a .vsix and install it with `code --install-extension`
```

Then set `vlang.compilerPath` to your `vlangc` if it is not on `PATH`. `vlang.includePaths` adds module directories; the workspace folders are always searched. `npm test` in that directory checks the grammar against every program in `test/` and the extension against a stand-in for the VS Code API.

### Language server

`vlangc lsp [-I dir...]` is a language server (LSP over stdio). It reports the same diagnostics as the compiler while you type. It also gives hover (types of variables, signatures of functions and methods), go to definition (also into imported modules), document symbols, completion and signature help. Completion lists the members after `module.`, `value.` and `Enum.` (fields, methods and the built-in container methods), and otherwise the locals, parameters and top-level names in scope at the cursor, plus keywords; each item carries its signature or type and the `//` comment above its declaration. Signature help shows the called function and the parameter being written; the built-in `std` and `net` functions carry parameter names too, as `os` does. Code being typed is rarely complete, so when the file does not parse as it is, the server cuts it at the cursor, closes the open brackets and blocks, and tries again, and finally analyzes just the file's imports: `net.` lists the module's functions even inside an unfinished function. Each analysis runs the compiler's front end in a child process, on the unsaved text of every open file, so a crash in the front end never takes the server down. Extra module directories can also come from `initializationOptions.includeDirs`.

Neovim (0.11+):

```lua
vim.lsp.config('vlang', { cmd = { 'vlangc', 'lsp' }, filetypes = { 'vlang' }, root_markers = { '.git' } })
vim.lsp.enable('vlang')
```

Vim with [vim-lsp](https://github.com/prabirshrestha/vim-lsp):

```vim
au User lsp_setup call lsp#register_server({'name': 'vlang', 'cmd': {_ -> ['vlangc', 'lsp']}, 'allowlist': ['vlang']})
```

## License

MIT License.
