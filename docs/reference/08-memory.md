# 8. 内存模型

vLang 不需要手动释放内存，也没有会暂停程序的垃圾回收。引用类型的对象由**引用计数**管理，最后一个引用消失时立即析构；引用计数无法释放的循环引用由**环回收器**处理。设计细节见 [内存模型设计文档](../memory-model.md) 和 [ABI v1](../abi.md)。

## 8.1 值与引用

| 类别 | 类型 | 赋值与传参 |
|---|---|---|
| 值 | 标量、`struct`、`union`、定长数组、`enum` | 复制整个值 |
| 引用 | `class` 对象、`string`、`vector`/`map`/`deque`/`queue`、`channel`、同步类型、函数值、`error` | 复制引用，计数加一 |
| 借用 | `span<T>` | 复制视图，不拥有元素，见 [2.5](02-types.md#25-视图-spant) |

值类型可以包含引用（例如含 `string` 字段的 `struct`），复制这样的值时其中的引用计数相应增加，销毁时相应减少。

```vlang
struct Tagged {
    let tag: string;
    let items: vector<int>;
}

func main() {
    let a = Tagged(tag: "a", items: [1]);
    let b = a;
    b.tag = "b";
    b.items.push(2);
    println(a.tag, b.tag, a.items.len());
}
```
```text
a b 2
```

`b` 是 `a` 的副本，修改 `b.tag` 不影响 `a`；但两者的 `items` 引用的是同一个 `vector`。

## 8.2 引用计数与析构

每个受管对象带有一个原子的引用计数。当最后一个强引用消失（变量离开作用域、被重新赋值、所在的对象被释放）时，对象立即析构：先运行它的析构函数 `~类名()`，再释放它持有的引用，最后释放内存。析构的时机是确定的，所以析构函数适合关闭文件、解锁、释放外部资源。

把引用设为 `nil` 就放弃了这个引用。vLang 没有 `delete`。

```vlang
class Resource {
    let name: string;
    Resource(name: string) {
        this.name = name;
        println("open", name);
    }
    ~Resource() { println("close", this.name); }
}

func use_one() {
    let r = new Resource("temp");
    println("using", r.name);
}

func main() {
    use_one();
    let keep = new Resource("kept");
    let other = keep;
    keep = nil;
    println("still alive:", other.name, live_objects());
    other = nil;
    println("done", live_objects());
}
```
```text
open temp
using temp
close temp
open kept
still alive: kept 1
close kept
done 0
```

## 8.3 弱引用

`weak T` 是不增加引用计数的引用，`T` 必须是类或函数类型。它用来表示“指回去”的关系（子节点指向父节点、观察者指向被观察者），避免形成循环。`w.get()` 返回一个强引用；目标已经释放时返回 `nil`。

```vlang
class Parent {
    let children: vector<Child>;
}

class Child {
    let parent: weak Parent;
}

func main() {
    let p = new Parent();
    let c = new Child();
    c.parent = p;
    p.children.push(c);
    println(c.parent.get() == p);
    p = nil;
    println(c.parent.get() == nil);
}
```
```text
true
true
```

## 8.4 环回收

两个对象互相持有强引用时，它们的计数永远不会降到零。环回收器定期检查可能成环的对象（使用 trial deletion 算法），把只被环内部引用的对象一起析构并释放。它在这些时候运行：

- 可能成环的候选对象达到阈值（`cycle_threshold()`，可以用 `set_cycle_threshold(n)` 调整）；
- 调用 `collect_cycles()`；
- 程序退出时。

对延迟敏感的代码段（例如一帧的渲染）可以用 `pause_cycles()` 和 `resume_cycles()` 暂时推迟自动回收。能用 `weak` 表示的关系应当用 `weak`，这样对象可以立即释放，不需要等待环回收。

```vlang
class Node {
    let next: Node;
    ~Node() { println("freed"); }
}

func main() {
    let a = new Node();
    let b = new Node();
    a.next = b;
    b.next = a;
    a = nil;
    b = nil;
    println("before", live_objects());
    collect_cycles();
    println("after", live_objects());
}
```
```text
before 2
freed
freed
after 0
```

## 8.5 诊断

- `live_objects()`、`live_bytes()`、`total_allocs()`、`total_freed()`、`total_collections()` 返回当前的统计，`memory_stats()` 把它们打印到标准错误，见 [11.1](11-stdlib.md#内存统计与环回收)。
- 运行程序时设置环境变量 `VLANG_LEAK_CHECK=1`，程序退出时报告没有释放的对象。

## 8.6 没有堆的环境

`--freestanding` 模式只链接最小的运行时，没有线程和环回收器；`--no-alloc` 在编译期禁止一切隐式的堆分配；宿主程序或内核可以用 `vlang_set_allocator` 提供自己的分配器。见 [10.6 freestanding](10-unsafe-ffi.md#106-freestanding-与无堆分配)。
