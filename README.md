# vLang (`vlangc`)

**vLang** (`.vl`) is a modern, LLVM-backed systems and userland programming language evolved from [L25-Compiler](https://github.com/Voltline/L25-Compiler), co-designed as the first-party userland language for [vOS](https://github.com/Voltline/vOS) (RV64).

## Key Features

- **Clean Modern Syntax**:
  - Free top-level declarations (`import`, `enum`, `class`, `extern func`, `func`, `func main() -> int`) without requiring a wrapper `program` block (legacy `program Name { ... main { ... } }` remains supported).
  - No trailing semicolons after block statements (`if`, `else if`, `while`, `for`, `spawn`, `select`).
  - `else if` chains, `break` / `continue`, compound assignments (`+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`), and `//` + `/* ... */` comments.
  - Bitwise operators (`&`, `|`, `^`, `~`, `<<`, `>>`), and comparisons usable as values (`let ok = a > 1;`).
  - Functions, classes, and methods may be used before they are declared, within and across files.
- **Errors as Values**: multiple return values, a built-in `error` type, `try` to propagate, and block-scoped `defer`.
- **Functions as Values**: `func(int) -> int` types and anonymous functions that capture by value.
- **Inheritance**: single inheritance with `extends`, mandatory `override`, and `super`.
- **Multiple Files**: `import net.http;` loads `net/http.vl`.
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

## Language Guide

### Multiple return values, `error`, and `try`

```vlang
import os;

func load(path: string) -> (string, error) {
    if (!os.exists(path)) { return "", error("not found: " + path); }
    return os.read_file(path), nil;
}

func line_count(path: string) -> (int, error) {
    let text = try load(path);      // on failure, returns the error to the caller
    let count = 0;
    for (let i = 0; i < strlen(text); i += 1) {
        if (text.substr(i, 1) == "\n") { count += 1; }
    }
    return count, nil;
}

func main() -> int {
    let n, err = line_count("notes.txt");
    if (err != nil) { output(err.message()); return 1; }
    output(n);
    return 0;
}
```

- `_` discards a value: `let _, err = load(path);`. `a, b = b, a;` assigns several targets at once.
- `let a, b = ...` reuses variables already declared in the same scope if their types match; at least one name must be new.
- `try` requires the enclosing function to return `error` as its only or last result; the other results are returned as default values.
- Discarding a returned `error` in a call statement produces a warning.
- `error` is a class and can be extended: `class IoError extends error { ... }`.

### `defer`

`defer statement;` or `defer { ... }` runs when the enclosing block (not the function) is left, in reverse order, including through `return`, `break`, `continue`, and `try`. The body is evaluated at that point, after the return value has been computed. It cannot contain `return` or `try`. `std.exit` does not run deferred statements.

### Functions as values

```vlang
func add(a: int, b: int) -> int { return a + b; }

func adder(n: int) -> func(int) -> int {
    return func(x: int) -> int { return x + n; };
}

main {
    let f: func(int, int) -> int = add;
    let handlers: map<string, func(int) -> int>;
    handlers["add5"] = adder(5);
    output(f(1, 2), handlers["add5"](1));
}
```

Anonymous functions capture by value when created, like `spawn`; captured variables keep their state between calls. Named nested functions capture by reference, and therefore cannot be used as values if they use outer variables. Built-in and `extern` functions must be wrapped in an anonymous function.

### Inheritance

```vlang
class Animal {
    let name: string;
    Animal(n: string) { this.name = n; }
    func hello() -> string { return "I am " + this.name; }
}

class Dog extends Animal {
    Dog(n: string) { super(n); }
    override func hello() -> string { return "woof, " + super.hello(); }
}

main {
    let a: *Animal = new Dog("rex");
    output(a.hello());              // woof, I am rex
}
```

- Every method can be overridden; `override` is required and the signature must match.
- `super(...)` must be the first statement of a constructor. If omitted, the parameterless base constructor is called. A class without constructors inherits those of its base.
- Destructors run from the derived class to the base class.
- Polymorphism works through pointers only; assigning a derived instance to a base class by value is an error. There is no downcast.
- `typename`, `fieldcount`, `methodcount`, `fieldname`, `methodname`, and `invoke` use the dynamic type of the object.

### Multiple files

`import a.b;` looks for `a/b.vl` (then `a/b.l25`) next to the importing file, then next to the main file. Members are accessed through the last segment: `b.func()`, `new b.Type()`, `b.ENUM_VALUE`. All top-level declarations are visible, cyclic imports are allowed, and imported files cannot contain `main`. `std`, `net`, and `os` are always the built-in modules.

## Memory and Concurrency Model

- **Strings** are values: each variable, field, and container element owns its own copy, released when its scope ends.
- **Containers and channels** are shared by reference: assigning, passing, or returning one refers to the same instance, which is freed with its last reference. Elements may be scalars, strings, containers, object pointers, or plain classes; classes holding strings, containers, or pointers must be stored as `*T`.
- **Objects** created with `new` are managed by an incremental tracing garbage collector (cycles are collected). `delete p` runs the destructor immediately and sets `p` to `nil`; the memory is reclaimed once no other alias can reach it.
- **`spawn { ... }`** captures outer variables by value: strings and arrays are copied, containers and channels are shared. `return;` ends the block. The program waits for all spawned tasks before exiting.
- **`channel<T>`** is an unbuffered rendezvous and `channel<T, N>` holds up to `N` elements. Receiving from a closed, drained channel yields the zero value (`let v, ok = ch.recv();` sets `ok` to `0`). Sending on, or closing, a closed channel aborts the program.
- Containers are not synchronized; coordinate concurrent access through channels.
- Out-of-range indexing of `vector` and `deque` aborts with a runtime panic.

## Build

Requires `flex`, `bison`, and LLVM (18–23, e.g., Homebrew `llvm` on macOS or `llvm-18` on Linux):

```bash
make vlangc        # Build the vlangc compiler
make libl25rt.a    # Build the host runtime library
make test          # Compile all cases in test/; run those with a .expected file
```

### Cross-Compiling for vOS (RV64)

```bash
./vlangc app.vl --target riscv64-unknown-linux-musl -emit-ir -o app.ll
```

Or use `toolchain/vlang-vos app.vl -o app.elf` from the sibling [vOS](https://github.com/Voltline/vOS) repository.

## License

MIT License.
