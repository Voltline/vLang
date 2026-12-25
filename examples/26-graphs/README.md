# 26-graphs: graph algorithms

Reads a road network, a build-dependency graph and a link graph from `roads.txt`, then runs Dijkstra's shortest paths (binary heap), Kruskal's minimum spanning tree (union-find with path compression), a topological build order (Kahn, with cycle detection) and Tarjan's strongly connected components.

```bash
vlangc run main.vl -- roads.txt
```

Shows: a recursive named nested function (`visit` in Tarjan's algorithm) that captures the surrounding vectors by reference, `queue<int>`, a method named with a keyword (`union`), multiple return values from `load`.
