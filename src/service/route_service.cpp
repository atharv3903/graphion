#include "service/route_service.h"

#include <stdexcept>

namespace graphion {

namespace {
using Clock = std::chrono::steady_clock;
double us_since(Clock::time_point t) { return std::chrono::duration<double, std::micro>(Clock::now() - t).count(); }
const std::string kResult = "result";
}  // namespace

RouteService::RouteService(DbPool& db, RouteServiceConfig cfg, obs::Registry& m)
    : db_(db),
      cfg_(cfg),
      adj_(cfg.adj_entries, cfg.epoch_checked_fills),
      routes_(cfg.route_entries),
      req_hit_(m.counter("graphion_route_requests_total", "Route requests by outcome", obs::Registry::label(kResult, "cache_hit"))),
      req_miss_(m.counter("graphion_route_requests_total", "Route requests by outcome", obs::Registry::label(kResult, "computed"))),
      req_notfound_(m.counter("graphion_route_requests_total", "Route requests by outcome", obs::Registry::label(kResult, "no_path"))),
      db_adj_queries_(m.counter("graphion_db_adj_queries_total", "Adjacency queries sent to MySQL (one per adjacency-cache miss)")),
      updates_(m.counter("graphion_edge_updates_total", "Edge updates applied")),
      route_seconds_(m.histogram("graphion_route_compute_seconds", "Server-side time to compute a route on a route-cache miss",
                                 obs::latency_buckets_seconds())),
      search_seconds_(m.histogram("graphion_search_seconds", "Dijkstra time excluding DB waits", obs::latency_buckets_seconds())),
      db_adj_seconds_(m.histogram("graphion_db_adj_seconds_per_route", "Total MySQL adjacency time per computed route",
                                  obs::latency_buckets_seconds())),
      settled_nodes_(m.histogram("graphion_search_settled_nodes", "Nodes settled per search",
                                 obs::exponential_buckets(16, 2, 12))) {
  // Cache counters live inside the caches (under their locks); exported at scrape time.
  auto adj = [this](auto field) { return [this, field] { return static_cast<double>(adj_.stats().*field); }; };
  m.counter_fn("graphion_adj_cache_total", "Adjacency cache lookups", adj(&AdjCache::Stats::hits), obs::Registry::label(kResult, "hit"));
  m.counter_fn("graphion_adj_cache_total", "Adjacency cache lookups", adj(&AdjCache::Stats::misses), obs::Registry::label(kResult, "miss"));
  m.counter_fn("graphion_adj_cache_evictions_total", "LRU evictions", adj(&AdjCache::Stats::evictions));
  m.counter_fn("graphion_adj_cache_invalidations_total", "Entries invalidated by updates", adj(&AdjCache::Stats::invalidations));
  m.counter_fn("graphion_adj_cache_stale_rejects_total", "Fills rejected by the epoch check", adj(&AdjCache::Stats::stale_rejects));
  m.gauge_fn("graphion_adj_cache_entries", "Entries currently cached", [this] { return static_cast<double>(adj_.stats().size); });
  m.gauge_fn("graphion_adj_cache_capacity", "Configured capacity", [this] { return static_cast<double>(adj_.capacity()); });
  auto rc = [this](auto field) { return [this, field] { return static_cast<double>(routes_.stats().*field); }; };
  m.counter_fn("graphion_route_cache_total", "Route cache lookups", rc(&RouteCache::Stats::hits), obs::Registry::label(kResult, "hit"));
  m.counter_fn("graphion_route_cache_total", "Route cache lookups", rc(&RouteCache::Stats::misses), obs::Registry::label(kResult, "miss"));
  m.counter_fn("graphion_route_cache_total", "Route cache lookups", rc(&RouteCache::Stats::stale), obs::Registry::label(kResult, "stale"));
  m.counter_fn("graphion_route_cache_evictions_total", "CLOCK evictions", rc(&RouteCache::Stats::evictions));
  m.gauge_fn("graphion_route_cache_entries", "Routes currently cached", [this] { return static_cast<double>(routes_.stats().size); });
  m.gauge_fn("graphion_graph_epoch", "Route-cache epoch (bumped by every update)", [this] { return static_cast<double>(routes_.epoch()); });
}

void RouteService::init() {
  auto lease = db_.acquire(std::chrono::seconds(10));
  if (!lease) throw std::runtime_error("init: no DB connection");
  meta_ = graph_store::load_meta(**lease);
}

RouteCache::Value RouteService::cached_route(std::uint32_t src, std::uint32_t dst) {
  if (!cfg_.route_cache) return nullptr;
  auto v = routes_.get(src, dst);
  if (v) req_hit_.inc();
  return v;
}

RouteOutcome RouteService::route(std::uint32_t src, std::uint32_t dst) {
  const auto t0 = Clock::now();
  RouteOutcome out;
  if (auto v = cached_route(src, dst)) {
    out.route = std::move(v);
    out.route_cache_hit = true;
    out.epoch = out.route->epoch;
    out.total_us = us_since(t0);
    return out;
  }
  // The epoch is read BEFORE the search: if an update lands during the search, the result carries
  // the older epoch and RouteCache::put drops it instead of caching a possibly outdated route.
  out.epoch = routes_.epoch();

  // A DB connection is borrowed lazily, on the first adjacency miss, and held for the rest of the
  // search (one search = one thread = one connection; no per-miss pool round trip).
  std::optional<DbPool::Lease> lease;
  CachingAdjacency adj(adj_, [&](std::uint32_t node) {
    if (!lease) {
      auto got = db_.acquire(std::chrono::milliseconds(cfg_.db_acquire_timeout_ms));
      if (!got) throw std::runtime_error("no database connection available");
      lease = std::move(*got);
    }
    try {
      return graph_store::load_adjacency(**lease, node);
    } catch (const mysql::Error&) {
      // A dead connection goes back to the pool marked broken, which destroys it.
      if ((*lease)->broken()) lease.reset();
      throw;
    }
  });
  adj.after_load_hook = after_load_hook;

  SearchStats st;
  auto result = std::make_shared<RouteResult>(dijkstra(meta_.node_count, src, dst, adj, &st));
  result->epoch = out.epoch;
  out.total_us = us_since(t0);
  out.db_us = adj.load_us;
  out.search_us = out.total_us - adj.load_us;
  out.adj_hits = adj.hits;
  out.adj_misses = adj.misses;

  req_miss_.inc();
  if (!result->found) req_notfound_.inc();
  db_adj_queries_.inc(adj.misses);
  route_seconds_.observe(out.total_us / 1e6);
  search_seconds_.observe(out.search_us / 1e6);
  db_adj_seconds_.observe(out.db_us / 1e6);
  settled_nodes_.observe(st.settled);

  out.route = result;
  if (cfg_.route_cache) routes_.put(src, dst, out.route);
  return out;
}

EdgeUpdateResult RouteService::update_edge(const EdgeUpdate& u) {
  auto lease = db_.acquire(std::chrono::milliseconds(cfg_.db_acquire_timeout_ms));
  if (!lease) throw std::runtime_error("no database connection available");
  const auto r = graph_store::update_edge(**lease, u);  // committed when this returns
  if (r.found) {
    adj_.invalidate(r.src_node);  // after commit (see adj_cache.h)
    routes_.bump_epoch();
    updates_.inc();
  }
  return r;
}

std::optional<std::uint32_t> RouteService::node_by_osm(std::int64_t osm_id) {
  auto lease = db_.acquire(std::chrono::milliseconds(cfg_.db_acquire_timeout_ms));
  if (!lease) throw std::runtime_error("no database connection available");
  return graph_store::node_by_osm(**lease, osm_id);
}

void RouteService::clear_caches() {
  adj_.clear();
  routes_.clear();
}

}  // namespace graphion
