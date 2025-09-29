#include "search/adjacency.h"

namespace graphion {

namespace {
using Clock = std::chrono::steady_clock;
double us_since(Clock::time_point t) { return std::chrono::duration<double, std::micro>(Clock::now() - t).count(); }
}  // namespace

Neighbors CachingAdjacency::neighbors(std::uint32_t node) {
  ++counters.lookups;
  if (touched_.touch(node)) ++counters.units_touched;
  if (auto v = cache_.get(node)) {
    ++counters.hits;
    return {*v, std::move(v)};
  }
  ++counters.misses;
  const std::uint64_t ticket = cache_.fill_ticket();  // BEFORE the read (see checked_lru.h)
  const auto t0 = Clock::now();
  auto list = std::make_shared<const AdjList>(load_(node));
  counters.load_us += us_since(t0);
  if (after_load_hook) after_load_hook(node);
  if (!cache_.insert(node, list, ticket)) ++counters.rejected_fills;
  return {*list, std::move(list)};  // the caller uses what it read either way; only caching it could be wrong
}

Neighbors BlockAdjacency::neighbors(std::uint32_t node) {
  ++counters.lookups;
  const std::uint32_t b = block_of(node, shift_);
  if (touched_.touch(b)) ++counters.units_touched;
  if (auto blk = cache_.get(b)) {
    ++counters.hits;
    const auto edges = blk->out(node);
    return {edges, std::move(blk)};
  }
  ++counters.misses;
  const std::uint64_t ticket = cache_.fill_ticket();  // BEFORE the read
  const auto t0 = Clock::now();
  auto blk = load_(b);
  counters.load_us += us_since(t0);
  if (after_load_hook) after_load_hook(b);
  if (!cache_.insert(b, blk, ticket)) ++counters.rejected_fills;
  const auto edges = blk->out(node);
  return {edges, std::move(blk)};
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
