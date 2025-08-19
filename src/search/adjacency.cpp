#include "search/adjacency.h"

namespace graphion {

AdjCache::Value CachingAdjacency::neighbors(std::uint32_t node) {
  if (auto v = cache_.get(node)) {
    ++hits;
    return v;
  }
  ++misses;
  const std::uint64_t ticket = cache_.fill_ticket();  // BEFORE the read (see adj_cache.h)
  const auto t0 = std::chrono::steady_clock::now();
  auto list = std::make_shared<const AdjList>(load_(node));
  load_us += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
  if (after_load_hook) after_load_hook(node);
  if (!cache_.insert(node, list, ticket)) ++rejected_fills;
  return list;  // the caller uses what it read either way; only caching it could be wrong
}

CsrAdjacency::CsrAdjacency(const CsrGraph& g) : lists_(g.n) {
  for (std::uint32_t u = 0; u < g.n; ++u) {
    AdjList l;
    for (auto e = g.out_begin(u); e < g.out_end(u); ++e) {
      l.push_back(AdjEdge{g.dst[e], g.cost_ms(e), g.length_m[e], e});
    }
    lists_[u] = std::make_shared<const AdjList>(std::move(l));
  }
}

}  // namespace graphion
