#include "search/adjacency.h"

namespace graphion {

namespace {
using Clock = std::chrono::steady_clock;
double us_since(Clock::time_point t) { return std::chrono::duration<double, std::micro>(Clock::now() - t).count(); }

template <class Fill>
void count_fill(AdjacencyCounters& c, const Fill& f) {
  if (f.loaded) ++c.misses;  // a DB query happened in this request
  if (f.waited) ++c.coalesced;
  if (!f.loaded && !f.waited) ++c.hits;  // another thread filled it between our get() and fill()
  if (f.rejected) ++c.rejected_fills;
}
}  // namespace

Neighbors CachingAdjacency::neighbors(std::uint32_t node) {
  ++counters.lookups;
  if (touched_.touch(node)) ++counters.units_touched;
  if (auto v = cache_.get(node)) {
    ++counters.hits;
    return {*v, std::move(v)};
  }
  const auto t0 = Clock::now();
  auto f = cache_.fill(
      node, [&] { return std::make_shared<const AdjList>(load_(node)); },
      after_load_hook ? std::function<void()>([&] { after_load_hook(node); }) : std::function<void()>());
  counters.load_us += us_since(t0);
  count_fill(counters, f);
  // The caller uses what was read either way; only caching it could be wrong (checked by fill).
  return {*f.value, std::move(f.value)};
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
  const auto t0 = Clock::now();
  auto f = cache_.fill(
      b, [&] { return load_(b); },
      after_load_hook ? std::function<void()>([&] { after_load_hook(b); }) : std::function<void()>());
  counters.load_us += us_since(t0);
  count_fill(counters, f);
  const auto edges = f.value->out(node);
  return {edges, std::move(f.value)};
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
