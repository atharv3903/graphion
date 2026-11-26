#pragma once
// Early-terminating Dijkstra (the resume's algorithm), on a per-thread reusable workspace.
//
// v1 allocated two hash maps per query and boxed every heap entry. Here:
//   * dist/parent arrays sized to the graph, allocated once per thread (thread_local) and "cleared"
//     in O(1) by bumping a generation stamp: entry v is valid only if stamp[v] == current generation;
//   * the heap holds packed 64-bit keys (dist << 32 | node): one integer compare, no allocations
//     beyond the vector's capacity, which is kept between queries;
//   * stale heap entries (a node pushed again with a better distance) are skipped on pop — v1 lacked
//     this check and re-expanded such nodes;
//   * the search stops as soon as the destination is popped (settled): its distance is final.

#include <cstdint>

#include "cache/route_cache.h"
#include "search/adjacency.h"

namespace graphion {

struct SearchStats {
  std::uint32_t settled = 0;      // nodes popped with their final distance
  std::uint32_t relaxations = 0;  // edges examined
  std::uint32_t pushes = 0;       // heap insertions
  std::uint32_t max_heap = 0;
};

// Shortest path from src to dst over `adj`, with node ids in [0, n). Unreachable -> found = false.
RouteResult dijkstra(std::uint32_t n, std::uint32_t src, std::uint32_t dst, AdjacencySource& adj,
                     SearchStats* stats = nullptr);

}  // namespace graphion
