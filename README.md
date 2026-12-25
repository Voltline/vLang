# vLang (`vlangc`)

**vLang** (`.vl`) is a modern, LLVM-backed systems and userland programming language evolved from [L25-Compiler](https://github.com/Voltline/L25-Compiler), co-designed as the first-party userland language for [vOS](https://github.com/Voltline/vOS) (RV64).

- **Documentation**: [Language Reference Manual (中文)](docs/language-reference.md) · [ABI v1](docs/abi.md) · [Memory Model](docs/memory-model.md) · [Value Types & Spans](docs/value-types.md) · [Roadmap](docs/roadmap.md)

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
  - Built-in scalar types: `int` (`i32`), `i64`, `bool` (`i1`), `byte` (`i8`), `float` (`f32`), `void`, `string`, arrays, classes (always references), `weak T`, enums, and generic containers (`vector<T>`, `map<K, V>`, `deque<T>`, `queue<T>`, `channel<T>`).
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

## Language Guide

### Printing, f-strings, and input

```vlang
func main() {
    println("sum", 1 + 2, true);            // sum 3 true
    println(f"{7:03} {255:08x} {3.14159:.2f} [{"ab":>4}] {'A':c}");

    print("Your age: ");
    let age, err = parse_int(readln());
    if (err != nil) { eprintln(err); return 1; }
    println(f"Next year: {age + 1}");

    let line, ok = readln();                // ok is false at the end of input
    while (ok) {
        println(line.trim());
        line, ok = readln();
    }
}
```

- `print` and `println` separate their arguments with a space; `eprint` and `eprintln` write to stderr. Numbers, `bool`, `string`, object references, and `error` (its message) can be printed.
- Only strings prefixed with `f` interpolate `{expr}`; write `{{` and `}}` for literal braces. A format is `{expr:[<|>][0][width][.precision][type]}`, where the type is one of `d x X o b c` (integers), `f e` (numbers), or `s` (strings). Numbers are right-aligned by default, everything else left-aligned.
- A function or method without `-> T` returns nothing; returning a value from it is an error. `func main()` exits with status 0, and `func main() -> int` exits with the value it returns. (Code written when an omitted type meant `int` can be updated with `tools/migrate_return_types.py`.)

### Lists, loops, and strings

```vlang
func main() {
    let args = ["ls", "-l"];                // vector<string>
    let none: vector<int> = [];             // an empty list needs a type
    args.push("/bin");
    for arg in args { println(arg); }

    let text = "a,b,c";
    println(text.len(), text[0] == 'a');    // 5 true
    for part in text.split(",") { print(part); }
    for c in text { print(f"{c:c}"); }      // c is a byte
}
```

- `for x in ...` iterates over the elements of a `vector` or `deque`, the keys of a `map` (in no particular order), the bytes of a `string`, and the messages of a `channel` until it is closed.
- `'a'` is a `byte`. `s[i]` returns the byte at `i` and aborts when out of range; strings cannot be modified in place.
- Strings compare with `==`, `!=`, `<`, `<=`, `>`, and `>=`, byte by byte.
- Escapes in strings and byte literals are `\n`, `\t`, `\r`, `\0`, `\\`, `\"`, `\'`, and `\xHH` (two hexadecimal digits), as in `"\x1b[1mbold\x1b[0m"`.
- String methods: `len`, `trim`, `split`, `substr`, `find`, `contains`, `replace` (first occurrence), `to_upper`, `to_lower`, `char_at` (`-1` when out of range).

### Multiple return values, `error`, and `try`

```vlang
import os;

func load(path: string) -> (string, error) {
    if (path == "") { return "", error("no file given"); }
    return os.read_file(path);
}

func line_count(path: string) -> (int, error) {
    let text = try load(path);      // on failure, returns the error to the caller
    let count = 0;
    for c in text {
        if (c == '\n') { count += 1; }
    }
    return count, nil;
}

func main() -> int {
    let n, err = line_count("notes.txt");
    if (err != nil) { eprintln(err); return 1; }
    println(n);
    return 0;
}
```

- `_` discards a value: `let _, err = load(path);`. `a, b = b, a;` assigns several targets at once.
- `let a, b = ...` reuses variables already declared in the same scope if their types match; at least one name must be new.
- `try` requires the enclosing function to return `error` as its only or last result; the other results are returned as default values.
- Discarding a returned `error` in a call statement produces a warning.
- `error` is a class and can be extended: `class IoError extends error { ... }`. `message()` returns its text and `kind()` a number that classifies it (0 unless overridden).

### `defer`

`defer statement;` or `defer { ... }` runs when the enclosing block (not the function) is left, in reverse order, including through `return`, `break`, `continue`, and `try`. The body is evaluated at that point, after the return value has been computed. It cannot contain `return` or `try`. `os.exit` does not run deferred statements.

### Functions as values

```vlang
func add(a: int, b: int) -> int { return a + b; }

func adder(n: int) -> func(int) -> int {
    return func(x: int) -> int { return x + n; };
}

func main() {
    let f: func(int, int) -> int = add;
    let handlers: map<string, func(int) -> int>;
    handlers["add5"] = adder(5);
    println(f(1, 2), handlers["add5"](1));
}
```

Anonymous functions capture by value when created, like `spawn`; captured variables keep their state between calls. Named nested functions capture by reference, and therefore cannot be used as values if they use outer variables. Built-in and `extern "C"` functions must be wrapped in an anonymous function.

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

func main() {
    let a: Animal = new Dog("rex");
    println(a.hello());              // woof, I am rex
}
```

- Every method can be overridden; `override` is required and the signature must match.
- `super(...)` must be the first statement of a constructor. If omitted, the parameterless base constructor is called. A class without constructors inherits those of its base.
- Destructors run from the derived class to the base class.
- Method and field names may be type names or keywords (`rect.union(other)`, `msg.int()`), since they only appear after `.`, `func` or `let` inside a class. Variables, parameters, functions and types cannot use keywords.
- A derived object can be assigned to a variable of a base class; method calls are dispatched on the dynamic type. There is no downcast.
- `typename`, `fieldcount`, `methodcount`, `fieldname`, `methodname`, and `invoke` use the dynamic type of the object.

### Generics and interfaces

Functions, classes and structs can take type parameters. Each use with different type arguments compiles a separate copy, so generic code runs as fast as code written for one type.

```vlang
interface Shape {
    func area() -> f64;
    func name() -> string;
}

class Circle implements Shape {
    let r: f64;
    Circle(r: f64) { this.r = r; }
    func area() -> f64 { return 3.0 * this.r * this.r; }
    func name() -> string { return "circle"; }
}

class Rect implements Shape {
    let w: f64;
    let h: f64;
    Rect(w: f64, h: f64) { this.w = w; this.h = h; }
    func area() -> f64 { return this.w * this.h; }
    func name() -> string { return "rect"; }
}

func max<T>(a: T, b: T) -> T {
    if (a > b) { return a; }
    return b;
}

class Stack<T> {
    let items: vector<T>;
    func push(x: T) { this.items.push(x); }
    func pop() -> T { return this.items.pop(); }
}

func largest<T: Shape>(items: vector<T>) -> string {
    let best = items[0];
    for x in items { if (x.area() > best.area()) { best = x; } }
    return best.name();
}

func main() {
    println(max(3, 7), max<f64>(2, 1.5), max("a", "b"));   // 7 2.000000 b
    let s = new Stack<string>();
    s.push("x");
    println(s.pop());                                       // x
    let shapes: vector<Shape> = [new Circle(1.0), new Rect(2.0, 2.0)];
    let total = 0.0;
    for sh in shapes { total += sh.area(); }                // dispatched at run time
    println(total, largest(shapes));                        // 7.000000 rect
}
```

- Type arguments are inferred from the arguments (`max(3, 7)`, `sum(stack)` for a `Stack<int>`); write them out when they cannot be (`max<f64>(2, 1.5)`, `new Stack<string>()`). Inside `Stack<T>`, `new Stack()` means `new Stack<T>()`.
- Generic classes can extend other classes, generic or not (`class Named<T> extends Stack<T>`), and generic code can be imported from another module.
- An `interface` lists methods. A class or struct says which interfaces it implements with `implements A, B`; the compiler checks that every method is there with the same signature. Interfaces a base class implements are implemented by its subclasses.
- A constraint `<T: Shape>` lets generic code call the interface's methods on `T`, and checks each type argument. Without a constraint, a generic body may use any operation and is checked when it is instantiated.
- An interface type (`Shape`, `vector<Shape>`) holds a reference to any class object that implements it, and its method calls are dispatched on the object's type. A struct can satisfy a constraint but cannot be stored as an interface value, since it is not a reference.
- Container and sync names (`vector`, `map`, `span`, `mutex`, ...) are only types when type arguments follow, so they can also be used as ordinary names: `let map = 3;`, `func queue()`.

### Operator overloading

A `struct` or `class` can define the arithmetic operators `+ - * / %`, negation, and subscripts. Each one is a method written `operator`:

```vlang
struct Vec3 {
    let x: f64;
    let y: f64;
    let z: f64;
    operator +(o: Vec3) -> Vec3 { return Vec3(x: this.x + o.x, y: this.y + o.y, z: this.z + o.z); }
    operator -(o: Vec3) -> Vec3 { return Vec3(x: this.x - o.x, y: this.y - o.y, z: this.z - o.z); }
    operator -() -> Vec3 { return Vec3(x: -this.x, y: -this.y, z: -this.z); }
    operator *(k: f64) -> Vec3 { return Vec3(x: this.x * k, y: this.y * k, z: this.z * k); }
    operator *(o: Vec3) -> Vec3 { return Vec3(x: this.x * o.x, y: this.y * o.y, z: this.z * o.z); }
}

struct Mat4 {
    let m: [16]f64;
    operator [](i: int) -> f64 { return this.m[i]; }
    operator []=(i: int, v: f64) { this.m[i] = v; }
}

func main() {
    let a = Vec3(x: 1.0, y: 2.0, z: 3.0);
    let b = a + a * 2 - -a;   // ordinary precedence: a + (a * 2) - (-a)
    b *= 0.5;                 // a op= b means a = a op b
    let t: Mat4;
    t[3] = b.x;
    println(t[3]);
}
```

- The value of the type is always on the left: `v * k` works, `k * v` does not. The operator is chosen by the type of the left operand.
- One operator may have several overloads with different parameter types (`Mat4 * Mat4`, `Mat4 * Vec3`). The overload whose parameter type matches exactly is chosen; otherwise, the only one the argument converts to (an integer to a float, a subclass to its base, `nil` to a reference).
- `operator -()` with no parameter is negation; with one, subtraction.
- `operator [](i)` reads `x[i]`; `operator []=(i, v)` makes `x[i] = v` work. A type with only `[]` is read-only.
- `a op= b` uses `operator op` and assigns the result back, so the result must have the type of `a`. On a type with `[]` and `[]=`, `x[i] op= v` reads with `[]` and writes with `[]=`. The left side, including the index, may not contain a call, since it is evaluated twice.
- Operators are methods: classes inherit them, and a subclass replaces one with `override operator`. Calls on a class reference are dispatched on the dynamic type, and a `nil` left side aborts as for any method call.
- Comparison, logical, bitwise and shift operators cannot be overloaded.

### Multiple files

`import a.b;` looks for `a/b.vl` next to the importing file, then next to the main file, then in the `-I` directories, the directories in `VLANG_PATH` (separated by `:`), and `<prefix>/lib/vlang` next to the compiler. Members are accessed through the last segment: `b.func()`, `new b.Type()`, `b.Enum.VALUE`. When two imports end in the same name, rename one: `import gfx.shapes as gshapes;`. Cyclic imports are allowed, and imported files cannot contain `main`. `std`, `net`, `os`, and `sys` are always the built-in modules.

Only top-level declarations marked `pub` can be used from other modules:

```vlang
// geometry/shapes.vl
pub struct Point { let x: int; let y: int; }
pub func make(x: int) -> Point { return Point(x: x, y: scale(x)); }
func scale(v: int) -> int { return v * 10; }   // internal to this module
```

- `pub` goes before `func`, `class`, `struct`, `union`, `enum`, `interface`, `const`, and `extern` declarations. Fields and methods of a visible type are all visible.
- For now, using a declaration without `pub` from another module is a warning; it will become an error. `tools/migrate_pub.py FILE...` adds `pub` to every top-level declaration of existing modules (except names starting with `__`), after which `pub` can be removed from what should stay internal.

### The `os` module

```vlang
import os;

func backup(path: string) -> error {
    let info = try os.stat(path);
    println(f"{path}: {info.size} bytes, mode {info.mode:o}");
    try os.write_file(path + ".bak", try os.read_file(path));
    return nil;
}

func main() {
    for name in os.args() { print(name, ""); }
    let err = backup("notes.txt");
    if (err != nil && err.kind() == os.Kind.NOT_FOUND) { eprintln(err); }

    let status, failed = os.run(["ls", "-l"]);          // waits, returns the exit status
    let text, bad = os.output(["uname", "-s"]);         // captures the output

    let interrupts = os.signals([os.SIGINT, os.SIGTERM]);
    println("press Ctrl+C");
    println("got signal", interrupts.recv());
}
```

| Area | Members |
|---|---|
| Environment | `args`, `env`, `set_env`, `environ`, `cwd`, `chdir`, `pid`, `uid`, `user_name`, `group_name`, `exit` |
| Whole files | `read_file`, `write_file`, `append_file` |
| `File` | from `open(path, "r" \| "w" \| "a" \| "r+")`, `stdin()`, `stdout()`, `stderr()`; methods `read(max)`, `read_all`, `readln`, `write`, `seek`, `flush`, `is_terminal`, `close` |
| File system | `stat`, `lstat` (a `Stat` with `size`, `mode`, `type`, `uid`, `gid`, `links`, `inode`, `mtime`, ...), `exists`, `is_dir`, `list_dir`, `mkdir`, `remove`, `rename`, `chmod`, `chown`, `symlink`, `link`, `readlink`, `set_times` |
| Processes | `run`, `output`, `start(command, input, output)` (a `Process` with `pid`, `wait`, `kill`), `pipe`, `kill` |
| Signals | `signals(list)` returns a channel that receives the listed signals instead of their default action |
| Terminal | `terminal_size` (columns, rows), `raw_mode`, `restore_mode` |

Functions that can fail return an `error` as their last result. Its `kind()` is one of `os.Kind.NOT_FOUND`, `os.Kind.EXISTS`, `os.Kind.PERMISSION`, `os.Kind.NOT_DIR`, `os.Kind.IS_DIR`, `os.Kind.NOT_EMPTY`, `os.Kind.INVALID`, `os.Kind.INTERRUPTED`, `os.Kind.BROKEN_PIPE`, `os.Kind.NO_SPACE`, `os.Kind.WOULD_BLOCK` (a non-blocking read or write that has nothing to do), or `os.Kind.OTHER`. `std` provides `time()` and `format_time(time, format)` for timestamps.

### The `sys` module

`import sys;` is a thin layer over POSIX file descriptors, for servers and system programs such as the vOS window server. Descriptors are plain `int`s. Functions return `error` (or a value and an `error`) like `os`. Constants use Linux numbering, and the runtime translates them on other systems. Features that only Linux and vOS have (`epoll`, `memfd`, seals, `eventfd`, `timerfd`) fail with `ENOSYS` elsewhere.

```vlang
import sys;

func serve(path: string) -> error {
    let server = try sys.unix_listen(path, sys.SOCK_STREAM);
    let client = try sys.accept(server);
    let buf: vector<byte> = [];
    buf.resize(64, 0);
    let fds: vector<int> = [];
    fds.resize(4, -1);
    let n, count = try sys.recv_fds(client, buf.span(), fds.span());   // bytes plus SCM_RIGHTS descriptors
    if (count > 0) {
        let surface = try sys.mmap(fds[0], 4096, sys.PROT_READ, sys.MAP_SHARED, 0);
        unsafe { println(rawptr<u32>(surface.addr).as_span(1024)[0]); }
    }
    println(n, buf.span().read_u32(0));
    return nil;
}
```

- Descriptors: `read`/`write` with byte spans, `close`, `ftruncate`, `fcntl` (raw), `set_nonblocking` (afterwards a read with no data fails with `kind() == sys.Kind.WOULD_BLOCK`; `sys.Kind` has the same values as `os.Kind`), `set_cloexec`, `ioctl(fd, request, arg)` (pass an address as `addr_of(x).addr()`), and seals on memfds: `add_seals`/`get_seals` with `F_SEAL_*`.
- Memory: `mmap(fd, len, prot, flags, offset)` returns a `Mapping` with `addr` and `len`, unmapped by `unmap()` or when it is destroyed. `m.bytes()` views it as `span<byte>`; for other element types write `unsafe { rawptr<u32>(m.addr).as_span(n, m) }`. Both views hold the mapping, so they can be returned from functions and the memory stays mapped while they are in use. Use `fd = -1` with `MAP_ANONYMOUS` for anonymous memory.
- Waiting: `poll(span<PollFd>, timeout_ms)`; `epoll_create`, `epoll_ctl(epfd, op, fd, events, data)` and `epoll_wait(epfd, span<EpollEvent>, timeout_ms)`; `eventfd`, `timerfd_create` with `timerfd_set(fd, initial_ns, interval_ns)`; and `monotonic_ns()`.
- Unix domain sockets: `unix_listen(path, type)`, `unix_connect`, `accept`, `socketpair(type)`, and `send_fds(fd, bytes, fds)` / `recv_fds(fd, buf, fds)` for passing descriptors. `SOCK_STREAM`, `SOCK_DGRAM` and `SOCK_SEQPACKET` are supported; macOS has no `SOCK_SEQPACKET` for Unix sockets.
- `memfd_create(name, flags)`.
- Every descriptor `sys` creates is close-on-exec, including received ones.
- `os` interop: `file.fd()` gives the descriptor of an `os.File`, which still owns it. `os.from_fd(fd, name)` wraps a descriptor in a `File` that takes ownership.

### Calling C libraries

Declare a C function with `extern "C"` to call it directly. Strings are passed as `const char *`, and a returned `char *` is copied when stored.

```vlang
extern "C" func labs(x: i64) -> i64;

func main() { println(labs(-5)); }
```

When C writes through an out parameter, pass the address of a local value with `addr_of(x)` inside `unsafe { }`. It returns `rawptr<T>`, where `T` is the type of `x`:

```vlang
struct Bit { let offset: u32; let length: u32; }
struct FbVar { let xres: u32; let yres: u32; let red: Bit; let rest: [36]u32; }
extern "C" func ioctl(fd: i32, request: u64, ...) -> i32;

func screen(fd: i32) -> u32 {
    let v: FbVar;
    unsafe {
        if (ioctl(fd, 0x4600, addr_of(v)) < 0) { return 0; }
        addr_of(v.red.offset).write(16); // a field, or an element of a fixed array: addr_of(a[i])
    }
    return v.xres;
}
```

- `x` must be a variable, a field (`v.red.offset`), a fixed array, or one of its elements (`a[i]`). Calls and other temporaries are refused.
- Only value types qualify: scalars, plain enums, `rawptr`, structs and unions, and fixed arrays. For a `string`, a container, or a `span`, take the data pointer with `span.raw_ptr()`; pass an object as its reference.
- The pointer is valid while `x` is in scope; nothing checks that it does not escape. A variable whose address is taken stays in memory, so reads and writes through the pointer are seen by later uses of `x`.
- A struct may contain managed fields (strings, objects). Writing such a field through the pointer bypasses reference counting, so only let C write plain data.

## Memory and Concurrency Model

Everything on the heap is reference counted and released as soon as its last reference goes away; destructors run at that moment, in a predictable order. The layout is frozen as [ABI v1](docs/abi.md); the design is in [docs/memory-model.md](docs/memory-model.md).

- **Classes are reference types.** `let b = a;` makes `b` refer to the same object. A class variable without an initializer is `nil`, and accessing a member through `nil` aborts with the source location. To release an object early, drop the reference: `p = nil;`.
- **Strings** are immutable and shared; concatenating or changing one produces a new string (appending in place when nothing else refers to it).
- **Containers and channels** are shared by reference too. Elements may be scalars, strings, objects, containers, tuples, and function values.
- **Cycles**: a field declared `weak T` does not keep its target alive; read it with `.get()`, which returns `nil` once the target is gone. Use it for back references such as a child pointing to its parent. Cycles of strong references are reclaimed by a cycle collector, which runs on demand (`collect_cycles()`), when enough candidates accumulate, and at exit; it waits while `spawn` tasks are running. `live_objects()` and `memory_stats()` help find leaks, and `VLANG_LEAK_CHECK=1` reports objects still alive at exit.

```vlang
class Node {
    let parent: weak Node;
    let children: vector<Node>;
    ~Node() { println("freed"); }
}

func main() {
    let root = new Node();
    let child = new Node();
    child.parent = root;           // no cycle: the back reference is weak
    root.children.push(child);
    root = nil;                    // root is freed here; child lives on through `child`
    println(child.parent.get() == nil);   // true
}
```
- **`spawn { ... }`** captures outer variables by value: strings, arrays and structs are copied, while references (objects, channels, locks) are shared. `return;` ends the block. The program waits for all spawned tasks before exiting.
- **`channel<T>`** is an unbuffered rendezvous and `channel<T, N>` holds up to `N` elements. Receiving from a closed, drained channel yields the zero value (`let v, ok = ch.recv();` sets `ok` to `false`). Sending on, or closing, a closed channel aborts the program. A value sent on a channel is handed over to the receiver: do not change it after sending.
- **Only shareable values may be captured by `spawn`**, which the compiler checks: scalars, enums, strings, `channel<T>`, the synchronization types below, and arrays, structs and tuples made of those. An object is shareable when every field of its class, and of each subclass, is `readonly` and shareable, so mutable shared state lives in a `readonly` `mutex<T>` or `atomic<T>` field. `vector`, `map`, `deque` and `queue` are not synchronized and cannot be captured: pass data through a channel, or put the container in a `mutex<T>`. Function values are refused too, since they may capture mutable state. Inside `unsafe { }` the check is skipped.
- Out-of-range indexing of `vector` and `deque` aborts with a runtime panic.

### Synchronization

Like containers, these types are references created on declaration (`let m: mutex<int>;`) and are shared by `spawn`:

| Type | Operations |
| --- | --- |
| `atomic<T>` (integers, `bool`) | `load()`, `store(v)`, `exchange(v)`, `compare_exchange(expected, desired) -> bool`, `fetch_add/sub/and/or/xor(v)` (return the old value; not for `bool`) |
| `mutex<T>`, `mutex` | `lock()`, `unlock()`, `try_lock() -> bool`; `get()` and `set(v)` reach the protected value while the lock is held |
| `rwlock<T>`, `rwlock` | `lock()` / `unlock()` (exclusive), `lock_shared()` / `unlock_shared()`, `try_lock()`, `try_lock_shared()`; `get()` under either lock, `set(v)` under `lock()` |
| `condvar` | `wait(m)`, `wait_for(m, ms) -> bool` (`false` on timeout), `notify_one()`, `notify_all()` |
| `once` | `call(f)` runs `f` the first time only; other callers wait until it has finished; `done()` |
| `cancel_token` | `cancel()`, `cancelled()`, `cancel_after(ms)`, `done()`: a `channel<bool>` closed on cancel |

Atomic operations take an optional last argument, `memory_order.relaxed`, `acquire`, `release`, `acq_rel` or `seq_cst` (the default). Locks are not recursive: locking a lock the thread already holds, unlocking one it does not hold, or calling `get()` without the lock aborts with a runtime panic rather than deadlocking or racing. Pair `lock()` with `defer unlock()`.

`std.after(ms)` returns a `channel<bool>` that receives `true` once after `ms` milliseconds, which gives `select` a timeout. A `select` case may receive without binding a variable:

```vlang
import std;

class Stats {
    let hits: readonly atomic<i64>;
    let names: readonly mutex<vector<string>>;
}

func main() {
    let stats = new Stats();
    let stop: cancel_token;
    let done: channel<bool>;
    for (let i = 0; i < 4; i += 1) {
        spawn {
            while (!stop.cancelled()) {
                stats.hits.fetch_add(1, memory_order.relaxed);
                std.sleep_ms(1);
            }
            stats.names.lock();
            defer stats.names.unlock();
            stats.names.get().push(f"worker {i}");
            done.send(true);
        }
    }
    stop.cancel_after(50);
    select {
        case stop.done().recv() { println("stopped"); }
        case std.after(1000).recv() { println("timed out"); }
    }
    for (let i = 0; i < 4; i += 1) { done.recv(); }
    stats.names.lock();
    println(stats.names.get().len(), stats.hits.load() > 0);   // 4 true
    stats.names.unlock();
}
```

## Build

Requires `flex`, `bison`, and LLVM (18–23, e.g., Homebrew `llvm` on macOS or `llvm-18` on Linux):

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

### Testing

`vlangc test [dir or file...]` finds every `*_test.vl` (default: the current directory, skipping hidden directories and `build`), compiles each file into a test program, and runs each test in its own process, so a panic or an endless loop fails only that test. A test is a top-level `func test_name() -> error` that returns `nil` to pass. Test files must not contain `main`; they can import modules like any other file.

```vlang
// strings_test.vl
import testing;

func shout(s: string) -> string { return s.to_upper() + "!"; }

func test_shout() -> error {
    try testing.equal(shout("hi"), "HI!", "shout");    // "shout: got X, want Y"
    return testing.expect(shout("").len() == 1, "empty input");
}
```

The built-in `testing` module has `expect(ok, what)`, `equal(got, want, what)`, `ok(err, what)` and `fail(what)`; each returns an `error` (or `nil`), so they compose with `try`. Options: `-run TEXT` runs only tests whose name contains TEXT, `-v` also shows the output of passing tests, `-timeout SECONDS` (default 60) limits each test, and `-I`, `-D`, `-g`, `-O` are passed to the compiler. The output lists `ok` or `FAIL` per test with the failing test's output and error, and the exit status is 1 when any test fails.

### Incremental builds

When `vlangc` links an executable, it splits the program into one LLVM module per source file and caches each module's object file, keyed by that module's IR and the backend command. Rebuilding after a change recompiles only the modules whose code actually changed (editing a comment, or a function body in another module, leaves the rest alone). Stale modules compile in parallel. The front end still reads the whole program, which keeps generics, interfaces and diagnostics exact.

- The cache lives in `--cache-dir DIR`, else `$VLANG_CACHE`, else `$XDG_CACHE_HOME/vlang` or `~/.cache/vlang`. Entries unused for 14 days are removed. `--no-cache` or `VLANG_CACHE=off` compiles the whole program as one module (slightly better cross-module inlining).
- `-v` reports how many modules were rebuilt. `-c`, `-S` and `-emit-ir` are unchanged.
- `vlangc -emit-interface main.vl` prints the interface metadata of every module in the program (JSON, format `vlm`, version 1): the module's imports, the signatures of its `pub` declarations, and hashes of its source and of its interface.

### Formatting

`vlangfmt` formats vLang source: 4-space indentation by brackets, one space around binary operators and after commas, `f(x)` / `if (x)` / `x[i]` / `vector<int>` spacing, at most one blank line, no trailing whitespace. It keeps your line breaks and comments, keeps continuation lines aligned inside parentheses, and never wraps lines. After formatting it re-reads the result and refuses to write it unless the tokens are exactly the same as before, so formatting cannot change a program.

```sh
vlangfmt file.vl            # print the formatted file
vlangfmt -w src/            # rewrite every .vl under src/ in place
vlangfmt --check .          # list unformatted files, exit 1 if any (for CI)
```

### Debugging

`vlangc -g app.vl -o app` adds DWARF debug information, so gdb (also on vOS) and lldb can set breakpoints on vLang functions and lines, step, and print parameters and local variables:

```bash
gdb -q -ex 'break total' -ex run ./app      # or: lldb -o 'b app.vl:10' -o run ./app
(gdb) info locals
(gdb) print *n                              # a class reference shows the object's fields
(gdb) print *label                          # a string shows len, cap and data
```

Functions appear under their vLang names, and the program's `main` is the vLang `main`. Types follow the [ABI](docs/abi.md): class values are pointers to their fields, structs are shown by value, `span` has `ptr`, `len` and `owner`, and containers, function values and interfaces are opaque pointers.

## Editor Support

`editors/vim` is a Vim plugin for `.vl` files: filetype detection, syntax highlighting (including `f"..."` interpolation), indentation, and comment settings. Add it to the runtime path, for example in `~/.vimrc`:

```vim
set runtimepath+=/path/to/vLang/editors/vim
filetype plugin indent on
syntax on
```

vOS ships it with its built-in Vim.

### Language server

`vlangc lsp [-I dir...]` is a language server (LSP over stdio). It reports the same diagnostics as the compiler while you type. It also gives hover (types of variables, signatures of functions and methods), go to definition (also into imported modules), document symbols, and completion after `module.` and `value.` (fields, methods and the built-in container methods), plus keywords and top-level names. Each analysis runs the compiler's front end in a child process, on the unsaved text of every open file, so a crash in the front end never takes the server down. Extra module directories can also come from `initializationOptions.includeDirs`.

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
