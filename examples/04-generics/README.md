# 04-generics: generic data structures

- `Heap<T>`: a binary heap ordered by a `func(T, T) -> bool` stored in a field. Used as a min-heap of ints and as a priority queue of `struct Task`.
- `LruCache<K, V>`: `map<K, Node<K, V>>` plus a doubly linked list whose back links are `weak`, so dropping the cache frees every node immediately with no cycle collection.
- `sort<T>`, `map_vec<A, B>`, `join<T>`: generic functions.

```bash
vlangc run main.vl
```

Note: interfaces cannot be generic, so there is no `Comparable<T>` constraint yet; ordering is passed in as a function value. `map_vec` needs explicit type arguments.
