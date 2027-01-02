# 9. 并发

vLang 的并发由三部分组成：`spawn` 启动在系统线程上运行的任务，通道在任务之间传递数据，锁和原子类型保护共享状态。编译器检查 `spawn` 捕获的值能否安全地在线程间共享。任务交给谁执行可以换（9.8 执行器），需要结果的任务用 `spawn -> T { ... }` 得到 `task<T>`（9.9）。

## 9.1 spawn

`spawn { ... }` 启动一个并发任务，立即返回，任务与当前代码同时运行。

- 任务**按值捕获**用到的外层变量：值类型复制一份，引用类型共享同一个对象（因此必须是可共享的类型，见 9.2）。
- 任务里 `return;` 结束任务，任务不能返回值。要取得结果，通过通道发送回来。
- `main` 返回之后、进程退出之前，运行时等待所有任务结束。
- 任务在线程池的系统线程上运行，同时运行的大致是 CPU 核数个；任务阻塞在通道、`sleep` 或网络上时补充线程。一直不阻塞的任务（计算、忙等）占满线程时，排队超过约 10 ms 的任务也会得到新线程，所以每个任务最终都会运行，只是线程数可能超过核数。在 vOS 上线程池交给内核的 workqueue：任务在任何系统调用里阻塞（读写文件、port、锁）内核都看得到，会立即唤醒或补充线程；任务还以 spawn 它的线程所请求的 QoS 类别运行。vOS 上的线程池优先领取较高 QoS 的任务，同档按入队顺序领取。队首等待达到 10 ms 时，优先领取等待最久的任务。这个阈值不保证任务在 10 ms 内开始执行。
- 线程池是工作窃取的：工作线程里 `spawn` 的任务（QoS 与它相同时）放进这个线程自己的队列，它先做自己最新的任务，空闲的线程从别的线程队列里偷最老的任务。主线程和其他线程 `spawn` 的任务进全局队列。
- `spawn(on: ex, qos: q) { ... }` 把任务交给执行器 `ex`、按类别 `q` 排队，两个名字都可以省略，见 9.8。
- `break`、`continue` 不能跨出任务的边界。

```vlang
func main() {
    let results = channel<int>(4);
    for (let i = 1; i <= 4; i += 1) {
        spawn {
            results.send(i * i);
        }
    }
    let sum = 0;
    for (let k = 0; k < 4; k += 1) { sum += results.recv(); }
    println("sum of squares", sum);
}
```
```text
sum of squares 30
```

## 9.2 可共享类型

`spawn` 只能捕获**可共享**的值：

- 标量、枚举、`string`（不可变）；
- 通道和同步类型：`channel`、`atomic`、`mutex`、`rwlock`、`condvar`、`once`、`cancel_token`；
- 完全由可共享的成员组成的数组、`struct` 和带负载的枚举；
- 所有字段都是 `readonly` 且可共享的类（包括所有子类的字段）。可变的共享状态放在 `readonly` 的 `mutex<T>` 或 `atomic<T>` 字段里；
- 目标可共享的 `weak` 引用。

不可共享：可变容器（`vector`、`map`、`deque`、`queue`）、函数值、视图和裸指针。在 `unsafe { ... }` 块里启动的 `spawn` 跳过这项检查，由程序员保证安全。

```vlang error
func main() {
    let shared: vector<int>;
    spawn {
        shared.push(1);
    }
}
```

```vlang
class Counter {
    let hits: readonly atomic<int>;
    let log: readonly mutex<vector<string>>;
}

func main() {
    let c = new Counter();
    let done = channel<bool>(8);
    for (let i = 0; i < 8; i += 1) {
        spawn {
            c.hits.fetch_add(1);
            c.log.lock();
            defer c.log.unlock();
            c.log.get().push("task");
            done.send(true);
        }
    }
    for (let i = 0; i < 8; i += 1) { done.recv(); }
    c.log.lock();
    println(c.hits.load(), c.log.get().len());
    c.log.unlock();
}
```
```text
8 8
```

## 9.3 通道

`channel<T>` 是任务之间传递 `T` 类型值的队列。`channel<T>(n)` 创建容量为 n 的有缓冲通道，`channel<T>()` 创建无缓冲通道（发送方等待接收方）；类型 `channel<T, N>` 表示容量为 N 的通道。通道是引用类型，可以被 `spawn` 捕获。

| 方法 | 说明 |
|---|---|
| `send(x)` | 发送；缓冲区满时等待；向已关闭的通道发送会 panic |
| `recv() -> T` | 接收；没有数据时等待；通道已关闭且取空时返回零值 |
| `let v, ok = ch.recv();` | 同上，`ok` 为 `false` 表示通道已关闭且取空 |
| `close()` | 关闭；之后仍可以取出剩余的数据；重复关闭会 panic |
| `closed() -> bool`、`len() -> int`、`cap() -> int`、`empty() -> bool` | 状态 |

`for x in ch { ... }` 接收所有数据，直到通道关闭且取空。

```vlang
func produce(out: channel<int>, n: int) {
    for (let i = 0; i < n; i += 1) { out.send(i); }
    out.close();
}

func main() {
    let ch = channel<int>(2);
    spawn { produce(ch, 5); }
    let total = 0;
    for x in ch { total += x; }
    let v, ok = ch.recv();
    println(total, v, ok, ch.closed());
}
```
```text
10 0 false true
```

## 9.4 select

`select` 同时等待多个通道操作，执行第一个能够进行的分支：

```vlang ignore
select {
    case v = ch.recv() { ... }          // 收到值，绑定到 v
    case other.recv() { ... }           // 收到值，丢弃
    case out.send(x) { ... }            // 发送成功
    default { ... }                     // 都不能立即进行时执行；没有 default 就等待
}
```

`std.after(ms)` 返回一个在 ms 毫秒后收到值的通道，用于超时；`cancel_token` 的 `done()` 返回一个取消时关闭的通道。

```vlang
import std;

func main() {
    let data = channel<string>(1);
    let quiet = channel<int>();
    data.send("ready");
    select {
        case msg = data.recv() { println("got", msg); }
        case quiet.recv() { println("never"); }
    }
    select {
        case quiet.recv() { println("never"); }
        default { println("nothing ready"); }
    }
    select {
        case quiet.recv() { println("never"); }
        case std.after(20).recv() { println("timeout"); }
    }
}
```
```text
got ready
nothing ready
timeout
```

## 9.5 锁与同步类型

同步类型在声明时就已创建好，不需要 `new`，可以被 `spawn` 捕获。锁都不可重入：同一个任务重复加锁、解开别人持有的锁、未持锁时调用 `get()`/`set()` 都会立即 panic。加锁后用 `defer` 解锁是推荐的写法。

| 类型 | 方法 |
|---|---|
| `mutex`、`mutex<T>` | `lock()` `unlock()` `try_lock() -> bool`；`mutex<T>` 另有 `get() -> T` `set(v)`，必须持有锁 |
| `rwlock`、`rwlock<T>` | `lock()` `unlock()` `try_lock()`（写锁）；`lock_shared()` `unlock_shared()` `try_lock_shared()`（读锁）；`get()` 需要任一种锁，`set(v)` 需要写锁；不能从读锁升级 |
| `condvar` | `wait(m: mutex)` 释放锁并等待，被唤醒后重新加锁；`wait_for(m, ms) -> bool` 超时返回 `false`；`notify_one()` `notify_all()` |
| `once` | `call(f: func())` 只执行一次 f，其他调用者等待它完成；`done() -> bool` |
| `cancel_token` | `cancel()` `cancelled() -> bool` `cancel_after(ms)` `done() -> channel<bool>` |

```vlang
func main() {
    let ready: once;
    let m: mutex<int>;
    let cv: condvar;
    let finished = channel<bool>(3);
    for (let i = 0; i < 3; i += 1) {
        spawn {
            ready.call(func() { println("initialized once"); });
            m.lock();
            m.set(m.get() + 1);
            cv.notify_all();
            m.unlock();
            finished.send(true);
        }
    }
    m.lock();
    while (m.get() < 3) { cv.wait(m); }
    println("count", m.get());
    m.unlock();
    for (let i = 0; i < 3; i += 1) { finished.recv(); }
}
```
```text
initialized once
count 3
```

## 9.6 数据并行

`std.parallel_for`、`std.parallel_chunks` 和 `std.parallel_reduce` 把一段下标切成块，在 spawn 用的线程池上同时执行，所有块做完才返回。工作线程可以一次领取多个块，每个块仍单独调用一次回调。调用方也参与执行，所以在线程池很忙时、或者嵌套使用时，也不会卡住。三个函数都可以在最后加一个具名参数 `on: ex`，把帮手任务交给执行器 ex（见 9.8），帮手任务的个数不超过 `ex.workers() - 1`；不写时用默认执行器。

| 函数 | 说明 |
|---|---|
| `std.parallel_for(lo, hi, grain) func(a: int, b: int) { ... }` | 对 `[lo, hi)` 的每一块 `[a, b)` 调用一次，块长为 grain（最后一块可能更短） |
| `std.parallel_chunks(out, grain) func(chunk: span<T>, start: int) { ... }` | 把 `out: span<T>` 切成块，每块拿到自己的 `chunk` 和它在 `out` 中的起点 |
| `std.parallel_reduce(lo, hi, grain, init, combine) func(a: int, b: int) -> T { ... }` | 每块算出一个 T，再从 init 起按块的顺序用 combine 合并，结果与线程数无关 |

函数体会在几个线程上同时运行，所以编译器检查它对外部变量的使用：

- 不能给外部的变量、外部对象的字段或外部容器的元素赋值。结果写进 `parallel_chunks` 分给这一块的 `chunk`，或者由 `parallel_reduce` 汇总。
- 外部的 `vector` 和定长数组只能用 `v[i]` 读、`v.len()` 取长度和 `simd<T, N>.load(v, i)` 读入；元素必须可以共享（见 [9.2](#92-可共享类型)）。
- 其他外部的值必须可以共享，和 `spawn` 捕获的值一样。

`unsafe` 块中的调用不做这些检查。

```vlang
import std;

func main() {
    let n = 1000;
    let src = vector<f32>(n, 0.0);
    for (let i = 0; i < n; i += 1) { src[i] = f32(i); }
    let doubled = vector<f32>(n, 0.0);
    std.parallel_chunks(doubled.span(), 128) func(chunk: span<f32>, start: int) {
        for (let i = 0; i < chunk.len(); i += 1) { chunk[i] = src[start + i] * 2.0; }
    };
    let total = std.parallel_reduce(0, n, 100, f64(0.0), func(a: f64, b: f64) -> f64 { return a + b; }) func(a: int, b: int) -> f64 {
        let s: f64 = 0.0;
        for (let i = a; i < b; i += 1) { s += f64(doubled[i]); }
        return s;
    };
    println(doubled[999], total);
}
```
```text
1998.000000 999000.000000
```

```vlang error
import std;

func main() {
    let count = 0;
    std.parallel_for(0, 100, 10) func(a: int, b: int) { count += b - a; };
}
```
```text
并行执行的代码不能修改外部的 count
```

## 9.8 执行器

`job` 是只执行一次的任务：`job { ... }` 创建它，捕获规则和 `spawn` 完全相同（按值捕获，必须可以共享）；`j.run()` 执行它，第二次执行会 panic。`job` 可以共享，也可以放进通道。没有函数体的 `let j: job;` 执行时什么也不做。`job` 只在紧跟 `{` 时是关键字，所以名为 `job` 的变量后面不能直接跟 `{`（例如 `match job { ... }`，这时给变量换个名字）。

执行器是实现了内建接口 `Executor` 的类：

```vlang ignore
interface Executor {
    func submit(j: job, q: qos);   // 安排 j 执行（可以马上执行，也可以交给别的线程）
    func workers() -> int;         // 同时执行任务的线程数，parallel_* 据此决定帮手任务的个数
}
enum qos { unspecified = 0, background = 1, utility = 2, normal = 3, initiated = 4, interactive = 5 }
```

`qos` 对应 vOS 的五档 QoS（unspecified 为提交者当前请求的类别）。运行时自己的线程池在 vOS 上按它调度并切换工作线程的类别，在 Linux 和 macOS 上只决定排队的先后。实现 `Executor` 的类必须可以在线程间共享（所有字段 `readonly` 且可共享，见 9.2），所以执行器可以被 `spawn` 捕获。

| 写法 | 说明 |
|---|---|
| `spawn(on: ex, qos: q) { ... }` | 就是 `ex.submit(job { ... }, q)`；省略 `on` 时交给默认执行器，省略 `qos` 时为 `qos.unspecified` |
| `std.pool()` | 运行时的工作窃取线程池（`spawn` 默认用的那个） |
| `std.threads()` | 每个任务一个新线程，适合长期运行、会一直阻塞的任务；`main` 返回后同样等它结束 |
| `std.parallel_for(..., on: ex)`、`parallel_chunks`、`parallel_reduce` | 帮手任务交给 ex；块的边界和合并顺序不变 |
| `std.set_default_executor(ex)` | 换掉整个程序的默认执行器：之后的 `spawn { }`、`spawn -> T { }` 和不写 `on` 的并行循环都交给 ex |
| `std.default_executor()` | 当前的默认执行器 |

默认执行器应当执行它收到的每个任务：丢掉一个由 `spawn { }` 交来的任务时，任务捕获的值不会被释放。执行器自己的实现里不要用不写 `on` 的 `spawn`，否则换成默认执行器后会交给自己。

```vlang
import std;

// 当场执行：整个程序按顺序运行，测试时结果可以重现
class Inline implements Executor {
    func submit(j: job, q: qos) { j.run(); }
    func workers() -> int { return 1; }
}

func main() {
    std.set_default_executor(new Inline());
    let order = channel<int>(4);
    for (let i = 0; i < 4; i += 1) {
        spawn { order.send(i); }
    }
    let done = channel<bool>(1);
    spawn(on: std.pool(), qos: qos.utility) { done.send(true); }
    println(order.recv(), order.recv(), order.recv(), order.recv(), done.recv());
}
```
```text
0 1 2 3 true
```

## 9.9 有结果的任务：`task<T>` 与 `task_group<T>`

`spawn -> T { ... }` 在默认执行器上运行函数体，立即得到一个 `task<T>`；函数体用 `return` 给出结果，捕获规则和 `spawn` 相同。也可以写 `spawn(on: ex, qos: q) -> T { ... }`。

| 方法 | 说明 |
|---|---|
| `t.wait() -> T` | 等任务做完并返回结果；可以多次调用，每次返回同一个结果 |
| `t.done() -> bool` | 是否已经做完 |

结果是可变容器时，`wait()` 每次返回的是同一个容器，只应由一个地方使用。

`task_group<T>` 收集一组任务：`g.add(t)` 加入一个任务，`g.next()` 返回最先做完、还没被取走的那个任务的结果（没有剩下的任务时 panic），`g.remaining()` 是还没被取走的个数，`g.all()` 按加入顺序返回全部结果，`g.len()` 是加入的任务数。`task_group` 对象被释放时会等它的任务全部做完，所以任务不会比它的组活得更久。

```vlang
import std;

func main() {
    let g = new task_group<int>();
    for (let i = 0; i < 4; i += 1) {
        g.add(spawn -> int { std.sleep_ms(40 - i * 10); return i * i; });
    }
    println(g.next(), g.remaining());
    let all = g.all();
    println(all[0], all[3], all.len());
}
```
```text
9 3
0 9 4
```

## 9.10 `async` 与 `await`

`spawn -> T` 的函数体占着一个线程，直到做完。要等的东西很多、每一步大多在等（网络、磁盘、另一个任务），就把函数写成 `async func`：`await` 等的东西还没好时，函数**挂起**，让出线程；好了以后，在原来的执行器上接着执行。

```vlang
import std;

async func fetch(id: int) -> string {
    let t = spawn -> string { std.sleep_ms(20); return f"item{id}"; };
    return await t;
}

async func both() -> string {
    let a = await fetch(1);
    let b = await fetch(2);
    return a + "," + b;
}

func main() {
    let t = async -> string { return await both(); };
    println(t.wait());
}
```
```text
item1,item2
```

规则：

- `await e` 只能写在 `async func` 或 `async { ... }` 的函数体里（里面的普通嵌套函数和匿名函数不算）。`e` 是 `task<T>`，或者一个 async 函数的调用；结果是 `T`。`defer` 里不能 `await`。
- async 函数只能用 `await f(...)` 调用。它同步地开始执行，直到第一次真正挂起；要等的已经做完时 `await` 不挂起，直接得到结果。
- 普通代码用 `async` 块进入 async 的世界：

| 写法 | 结果 |
|---|---|
| `async { ... }` | 在默认执行器上启动，不等它 |
| `async -> T { ... }` | 得到 `task<T>`，函数体 `return` 给出结果；可以 `wait()`、放进 `task_group`，也可以在别的 async 函数里 `await` |
| `async(on: ex, qos: q) ...` | 在执行器 `ex` 上启动，并且之后每次恢复都交给 `ex`；两个参数都可以省略 |

- 捕获规则与 `spawn -> T` 相同。async 函数的参数由函数自己持有，挂起期间也不会失效。
- 一个 async 函数恢复时在哪个线程上，由它所在的执行器决定：默认执行器的工作线程池里，可能每次不是同一个线程；单线程的执行器（例如界面线程的事件循环，实现 `submit` 时把任务放进自己的队列）上，每次都在那个线程上。
- 实现：async 函数编成 LLVM 的无栈协程，每次调用分配一个帧（协程状态），执行到末尾时释放。没有 `await` 的时候，代价和普通调用差不多。
- 协程由 clang 的优化流水线拆分，`llc` 不做这一步：`-emit-ir` 得到的 IR 里有 async 函数时，交给 `clang -c` 编译，或先过 `opt -passes='coro-early,cgscc(coro-split),coro-cleanup'`。vOS 上的 vlangc 遇到这样的程序会自己改用 clang。

## 9.7 原子类型

`atomic<T>`（T 为整数或 `bool`）提供不需要加锁的读写：

| 方法 | 说明 |
|---|---|
| `load() -> T`、`store(v)` | 读、写 |
| `exchange(v) -> T` | 写入新值，返回旧值 |
| `compare_exchange(expected, desired) -> bool` | 当前值等于 expected 时写入 desired 并返回 `true` |
| `fetch_add(v)` `fetch_sub(v)` `fetch_and(v)` `fetch_or(v)` `fetch_xor(v)` → `T` | 运算并返回旧值（不用于 `bool`） |

每个方法可以多加一个内存序参数，必须直接写 `memory_order.relaxed`、`memory_order.acquire`、`memory_order.release`、`memory_order.acq_rel` 或 `memory_order.seq_cst`，默认是 `seq_cst`。`load` 不接受 `release` 和 `acq_rel`，`store` 不接受 `acquire` 和 `acq_rel`。

```vlang
func main() {
    let n: atomic<i64>;
    let flag: atomic<bool>;
    n.store(5, memory_order.release);
    let old = n.fetch_add(10, memory_order.relaxed);
    let swapped = n.compare_exchange(15, 100);
    flag.store(true);
    println(old, swapped, n.load(memory_order.acquire), flag.exchange(false), flag.load());
}
```
```text
5 true 100 true false
```
