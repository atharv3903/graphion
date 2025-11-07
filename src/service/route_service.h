#pragma once
// RouteService: the routing engine without HTTP. Used by the server's handlers and, unchanged, by
// the in-process tools (route_bench, cache_sweep), so measured behaviour is the server's behaviour.
//
//   route(src, dst):  T1 route cache -> (miss) Dijkstra over the T2 adjacency cache -> (miss) MySQL
//   update_edge(...): MySQL transaction, THEN invalidate the source node's adjacency (its node entry
//                     or its whole block) and bump the route-cache epoch (order matters, checked_lru.h)
//
// Tier 2 granularity (stage 5, scope item #3):
//   block (default)  one entry = out-edges of 128 consecutive (Hilbert-ordered) nodes, loaded with
//                    one range query; 2,048 entries hold 262,144 nodes
//   node             one entry = one node (the Go v1 design); 2,048 entries hold 2,048 nodes

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>

#include "cache/adj_cache.h"
#include "cache/block.h"
#include "cache/route_cache.h"
#include "obs/metrics.h"
#include "search/adjacency.h"
#include "search/dijkstra.h"
#include "store/db_pool.h"
#include "store/graph_store.h"

namespace graphion {

enum class AdjGranularity { Node, Block };
const char* to_string(AdjGranularity g) noexcept;

// Tier-2 implementation: one global mutex (stages 3-5), the sharded cache (#4, stage 6), or the
// lock-free-read QSBR cache (#5, stage 7, default).
enum class AdjCacheImpl { Global, Sharded, Qsbr };
const char* to_string(AdjCacheImpl i) noexcept;

struct RouteServiceConfig {
  AdjGranularity granularity = AdjGranularity::Block;
  std::size_t adj_entries = 2048;  // entries: nodes (node granularity) or blocks (block granularity)
  std::uint32_t block_shift = kDefaultBlockShift;
  AdjCacheImpl impl = AdjCacheImpl::Qsbr;
  std::size_t qsbr_retire_budget_bytes = 64u << 20;  // qsbr only
  std::size_t shards = 16;           // sharded only
  bool sampled_promotion = true;     // sharded only
  std::uint32_t promote_gap_ticks = 1;
  bool coalesce_misses = true;       // sharded only
  std::size_t route_entries = 65536;
  bool route_cache = true;
  bool epoch_checked_fills = true;
  unsigned db_acquire_timeout_ms = 200;
};

struct RouteOutcome {
  RouteCache::Value route;  // never null when ok
  bool route_cache_hit = false;
  std::uint32_t adj_lookups = 0, adj_hits = 0, adj_misses = 0;  // DB adjacency queries = adj_misses
  std::uint32_t units_touched = 0;  // distinct cache units (nodes or blocks) the search needed
  std::uint32_t rejected_fills = 0;
  std::uint32_t coalesced = 0;  // misses served by another request's in-flight load
  double db_us = 0, search_us = 0, total_us = 0;
  std::uint64_t epoch = 0;
};

class RouteService {
 public:
  RouteService(DbPool& db, RouteServiceConfig cfg, obs::Registry& metrics);

  // Reads graph_meta (node count). Call once before routing.
  void init();
  std::uint32_t node_count() const noexcept { return meta_.node_count; }
  const GraphMeta& meta() const noexcept { return meta_; }

  // Route-cache-only lookup: cheap, safe to call on an event-loop thread. nullptr = must compute.
  RouteCache::Value cached_route(std::uint32_t src, std::uint32_t dst);

  // Full computation (blocking: may read MySQL). Call on a worker thread. Throws mysql::Error on DB
  // failure, std::runtime_error if no DB connection could be acquired in time.
  RouteOutcome route(std::uint32_t src, std::uint32_t dst);

  EdgeUpdateResult update_edge(const EdgeUpdate& u);
  std::optional<std::uint32_t> node_by_osm(std::int64_t osm_id);
  void clear_caches();
  void clear_adj_cache();

  // Tier-2 statistics of whichever granularity is active.
  CacheStats adj_stats() const;
  std::uint32_t adj_unit_nodes() const noexcept {  // nodes per cache entry: 1 or 2^block_shift
    return cfg_.granularity == AdjGranularity::Node ? 1u : (1u << cfg_.block_shift);
  }
  UnitCache<AdjList>& node_cache();  // node granularity only (throws std::logic_error otherwise)
  UnitCache<Block>& block_cache();   // block granularity only
  std::uint64_t adj_hits_total() const noexcept { return adj_hits_.value(); }
  QsbrDomain& qsbr_domain() noexcept { return qsbr_; }
  std::uint64_t qsbr_budget_bypasses() const;
  RouteCache& route_cache() noexcept { return routes_; }
  const RouteServiceConfig& config() const noexcept { return cfg_; }

  // Test hook forwarded to every request's adjacency source; argument = node id or block id.
  std::function<void(std::uint32_t)> after_load_hook;

 private:
  DbPool& db_;
  RouteServiceConfig cfg_;
  GraphMeta meta_;
  // QSBR domain first: destroyed after the caches, so it frees whatever they retired last.
  QsbrDomain qsbr_;
  // Exactly one cache exists: per granularity, either a UnitCache (global/sharded, built in the
  // constructor) or a QsbrCache (built in init(), which learns the key space from graph_meta).
  std::unique_ptr<UnitCache<AdjList>> node_cache_;
  std::unique_ptr<UnitCache<Block>> block_cache_;
  std::unique_ptr<QsbrCache<AdjList>> qsbr_node_;
  std::unique_ptr<QsbrCache<Block>> qsbr_block_;
  RouteCache routes_;

  // Metrics recorded on the request path.
  obs::Counter& req_hit_;
  obs::Counter& req_miss_;
  obs::Counter& req_notfound_;
  obs::Counter& db_adj_queries_;
  obs::Counter& updates_;
  // Counted per request (summed once per route), not inside the cache: keeps hit counting off the
  // shared cache lines of the read path. Exported through counter_fn.
  obs::Counter adj_hits_;
  obs::Counter adj_coalesced_;
  obs::Histogram& route_seconds_;
  obs::Histogram& search_seconds_;
  obs::Histogram& db_adj_seconds_;
  obs::Histogram& settled_nodes_;
  obs::Histogram& units_touched_;
  obs::Histogram& db_queries_per_route_;
};

}  // namespace graphion
