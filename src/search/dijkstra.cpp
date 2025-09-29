#include "search/dijkstra.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <vector>

namespace graphion {

namespace {

constexpr std::uint32_t kInf = std::numeric_limits<std::uint32_t>::max();

struct Workspace {
  std::vector<std::uint32_t> dist, parent, parent_len, stamp;
  std::vector<std::uint64_t> heap;
  std::uint32_t gen = 0;

  void prepare(std::uint32_t n) {
    if (dist.size() != n) {
      dist.assign(n, kInf);
      parent.assign(n, kInf);
      parent_len.assign(n, 0);
      stamp.assign(n, 0);
      gen = 0;
    }
    if (++gen == 0) {  // 2^32 queries on this thread: wrap safely by clearing stamps once
      std::fill(stamp.begin(), stamp.end(), 0);
      gen = 1;
    }
    heap.clear();
  }
  bool seen(std::uint32_t v) const { return stamp[v] == gen; }
  std::uint32_t d(std::uint32_t v) const { return seen(v) ? dist[v] : kInf; }
};

thread_local Workspace tl_ws;

inline std::uint64_t pack(std::uint32_t d, std::uint32_t v) { return (std::uint64_t{d} << 32) | v; }

}  // namespace

RouteResult dijkstra(std::uint32_t n, std::uint32_t src, std::uint32_t dst, AdjacencySource& adj, SearchStats* stats) {
  RouteResult r;
  SearchStats st;
  if (src >= n || dst >= n) return r;
  Workspace& ws = tl_ws;
  ws.prepare(n);
  auto& heap = ws.heap;
  const auto cmp = std::greater<std::uint64_t>{};  // min-heap on (dist, node)

  ws.stamp[src] = ws.gen;
  ws.dist[src] = 0;
  ws.parent[src] = kInf;
  ws.parent_len[src] = 0;
  heap.push_back(pack(0, src));
  ++st.pushes;

  bool reached = false;
  while (!heap.empty()) {
    std::pop_heap(heap.begin(), heap.end(), cmp);
    const std::uint64_t top = heap.back();
    heap.pop_back();
    const auto du = static_cast<std::uint32_t>(top >> 32);
    const auto u = static_cast<std::uint32_t>(top & 0xffffffffu);
    if (du > ws.dist[u]) continue;  // stale entry: u was already settled with a smaller distance
    ++st.settled;
    if (u == dst) {
      reached = true;
      break;  // early termination: dst's distance is final once it is popped
    }
    const Neighbors nb = adj.neighbors(u);  // nb.owner keeps the edges (list or block) alive while we iterate
    for (const AdjEdge& e : nb.edges) {
      ++st.relaxations;
      const std::uint64_t nd64 = std::uint64_t{du} + e.cost_ms;
      if (nd64 >= kInf) continue;
      const auto nd = static_cast<std::uint32_t>(nd64);
      if (nd < ws.d(e.dst)) {
        ws.stamp[e.dst] = ws.gen;
        ws.dist[e.dst] = nd;
        ws.parent[e.dst] = u;
        ws.parent_len[e.dst] = e.length_m;
        heap.push_back(pack(nd, e.dst));
        std::push_heap(heap.begin(), heap.end(), cmp);
        ++st.pushes;
        st.max_heap = std::max<std::uint32_t>(st.max_heap, static_cast<std::uint32_t>(heap.size()));
      }
    }
  }

  if (reached) {
    r.found = true;
    r.cost_ms = ws.dist[dst];
    for (std::uint32_t v = dst; v != kInf; v = ws.parent[v]) {
      r.path.push_back(v);
      r.length_m += ws.parent_len[v];
    }
    std::reverse(r.path.begin(), r.path.end());
  }
  r.settled = st.settled;
  if (stats) *stats = st;
  return r;
}

}  // namespace graphion
