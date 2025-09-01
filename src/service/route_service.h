#pragma once
// RouteService: the routing engine without HTTP. Used by the server's handlers and, unchanged, by
// the in-process benchmark (tools/route_bench), so measured behaviour is the server's behaviour.
//
//   route(src, dst):  T1 route cache -> (miss) Dijkstra over T2 adjacency cache -> (miss) MySQL
//   update_edge(...): MySQL transaction, THEN invalidate the source node's adjacency and bump the
//                     route-cache epoch (order matters, see adj_cache.h)

#include <chrono>
#include <cstdint>
#include <optional>

#include "cache/adj_cache.h"
#include "cache/route_cache.h"
#include "obs/metrics.h"
#include "search/dijkstra.h"
#include "store/db_pool.h"
#include "store/graph_store.h"

namespace graphion {

struct RouteServiceConfig {
  std::size_t adj_entries = 2048;
  std::size_t route_entries = 65536;
  bool route_cache = true;
  bool epoch_checked_fills = true;
  unsigned db_acquire_timeout_ms = 200;
};

struct RouteOutcome {
  RouteCache::Value route;  // never null when ok
  bool route_cache_hit = false;
  std::uint32_t adj_hits = 0, adj_misses = 0;  // DB adjacency queries = adj_misses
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

  AdjCache& adj_cache() noexcept { return adj_; }
  RouteCache& route_cache() noexcept { return routes_; }
  const RouteServiceConfig& config() const noexcept { return cfg_; }

  // Test hook forwarded to every request's CachingAdjacency.
  std::function<void(std::uint32_t)> after_load_hook;

 private:
  DbPool& db_;
  RouteServiceConfig cfg_;
  GraphMeta meta_;
  AdjCache adj_;
  RouteCache routes_;

  // Metrics recorded on the request path.
  obs::Counter& req_hit_;
  obs::Counter& req_miss_;
  obs::Counter& req_notfound_;
  obs::Counter& db_adj_queries_;
  obs::Counter& updates_;
  obs::Histogram& route_seconds_;
  obs::Histogram& search_seconds_;
  obs::Histogram& db_adj_seconds_;
  obs::Histogram& settled_nodes_;
};

}  // namespace graphion
