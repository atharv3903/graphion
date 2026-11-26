#include "graph/oracle.h"

#include <functional>
#include <queue>
#include <utility>

namespace graphion::oracle {

namespace {
using Item = std::pair<std::uint64_t, std::uint32_t>;  // (distance, node)
using MinHeap = std::priority_queue<Item, std::vector<Item>, std::greater<>>;

std::vector<std::uint64_t> run(const CsrGraph& g, std::uint32_t src, std::uint32_t target) {
  std::vector<std::uint64_t> dist(g.n, kUnreachable);
  MinHeap pq;
  dist[src] = 0;
  pq.emplace(0, src);
  while (!pq.empty()) {
    auto [d, u] = pq.top();
    pq.pop();
    if (d > dist[u]) continue;  // stale entry
    if (u == target) break;
    for (std::uint32_t e = g.out_begin(u); e < g.out_end(u); ++e) {
      const std::uint64_t nd = d + g.cost_ms(e);
      if (nd < dist[g.dst[e]]) {
        dist[g.dst[e]] = nd;
        pq.emplace(nd, g.dst[e]);
      }
    }
  }
  return dist;
}
}  // namespace

std::vector<std::uint64_t> sssp(const CsrGraph& g, std::uint32_t src) { return run(g, src, kNoNode); }

std::uint64_t shortest_cost(const CsrGraph& g, std::uint32_t s, std::uint32_t t) { return run(g, s, t)[t]; }

std::vector<bool> reachable(const CsrGraph& g, std::uint32_t src, bool reverse) {
  // Reverse adjacency built on demand (only used by tests/tools).
  std::vector<std::vector<std::uint32_t>> rev;
  if (reverse) {
    rev.resize(g.n);
    for (std::uint32_t u = 0; u < g.n; ++u)
      for (std::uint32_t e = g.out_begin(u); e < g.out_end(u); ++e) rev[g.dst[e]].push_back(u);
  }
  std::vector<bool> seen(g.n, false);
  std::vector<std::uint32_t> stack{src};
  seen[src] = true;
  while (!stack.empty()) {
    const std::uint32_t u = stack.back();
    stack.pop_back();
    auto visit = [&](std::uint32_t v) {
      if (!seen[v]) {
        seen[v] = true;
        stack.push_back(v);
      }
    };
    if (reverse) {
      for (std::uint32_t v : rev[u]) visit(v);
    } else {
      for (std::uint32_t e = g.out_begin(u); e < g.out_end(u); ++e) visit(g.dst[e]);
    }
  }
  return seen;
}

}  // namespace graphion::oracle
