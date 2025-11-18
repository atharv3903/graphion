#include "service/route_service.h"

#include <algorithm>
#include <stdexcept>

#include "cache/sharded_lru.h"

namespace graphion {

namespace {
using Clock = std::chrono::steady_clock;
double us_since(Clock::time_point t) { return std::chrono::duration<double, std::micro>(Clock::now() - t).count(); }
const std::string kResult = "result";
}  // namespace

const char* to_string(AdjGranularity g) noexcept { return g == AdjGranularity::Node ? "node" : "block"; }
const char* to_string(AdjCacheImpl i) noexcept {
  switch (i) {
    case AdjCacheImpl::Global: return "global";
    case AdjCacheImpl::Sharded: return "sharded";
    case AdjCacheImpl::Qsbr: return "qsbr";
  }
  return "?";
}

namespace {
template <class V>
std::unique_ptr<UnitCache<V>> make_cache(const RouteServiceConfig& c) {
  if (c.impl == AdjCacheImpl::Global) return std::make_unique<CheckedLru<V>>(c.adj_entries, c.epoch_checked_fills);
  ShardedCacheOptions o;
  o.capacity = c.adj_entries;
  o.shards = c.shards;
  o.sampled_promotion = c.sampled_promotion;
  o.promote_gap_ticks = c.promote_gap_ticks;
  o.coalesce_misses = c.coalesce_misses;
  o.epoch_checked_fills = c.epoch_checked_fills;
  return std::make_unique<ShardedLru<V>>(o);
}
}  // namespace

RouteService::RouteService(DbPool& db, RouteServiceConfig cfg, obs::Registry& m)
    : db_(db),
      cfg_(cfg),
      routes_(cfg.route_entries),
      req_hit_(m.counter("graphion_route_requests_total", "Route requests by outcome", obs::Registry::label(kResult, "cache_hit"))),
      req_miss_(m.counter("graphion_route_requests_total", "Route requests by outcome", obs::Registry::label(kResult, "computed"))),
      req_notfound_(m.counter("graphion_route_requests_total", "Route requests by outcome", obs::Registry::label(kResult, "no_path"))),
      db_adj_queries_(m.counter("graphion_db_adj_queries_total",
                                "Adjacency queries sent to MySQL (one per adjacency-cache miss: a node or a block)")),
      updates_(m.counter("graphion_edge_updates_total", "Edge updates applied")),
      route_seconds_(m.histogram("graphion_route_compute_seconds", "Server-side time to compute a route on a route-cache miss",
                                 obs::latency_buckets_seconds())),
      search_seconds_(m.histogram("graphion_search_seconds", "Dijkstra time excluding DB waits", obs::latency_buckets_seconds())),
      db_adj_seconds_(m.histogram("graphion_db_adj_seconds_per_route", "Total MySQL adjacency time per computed route",
                                  obs::latency_buckets_seconds())),
      settled_nodes_(m.histogram("graphion_search_settled_nodes", "Nodes settled per search",
                                 obs::exponential_buckets(16, 2, 12))),
      units_touched_(m.histogram("graphion_adj_units_touched_per_route",
                                 "Distinct adjacency-cache units (nodes or blocks) one search needed",
                                 obs::exponential_buckets(1, 2, 16))),
      db_queries_per_route_(m.histogram("graphion_db_adj_queries_per_route", "DB adjacency queries of one computed route",
                                        obs::exponential_buckets(1, 2, 16))),
      tailer_lag_(m.histogram("graphion_tailer_lag_seconds",
                              "Changelog row: commit (created_at) to applied in this process", obs::latency_buckets_seconds())),
      rows_applied_(m.counter("graphion_changelog_rows_applied_total", "Changelog rows applied by this process's tailer")),
      seqs_applied_(m.counter("graphion_changelog_seqs_applied_total", "Epochs (transactions) applied by the tailer")),
      gaps_(m.counter("graphion_changelog_gaps_total", "Epochs found missing in the changelog (must stay 0)")),
      tailer_errors_(m.counter("graphion_tailer_errors_total", "Tailer polls that failed (DB errors)")) {
  m.gauge_fn("graphion_applied_epoch", "Highest changelog seq applied to this process's caches",
             [this] { return static_cast<double>(applied_epoch()); });
  m.gauge_fn("graphion_tailer_last_poll_age_seconds", "Seconds since the tailer last read the committed epoch",
             [this] { return tailer_last_poll_age_seconds(); });
  if (cfg_.block_shift > 16) throw std::invalid_argument("block_shift must be <= 16");
  if (cfg_.shards == 0) throw std::invalid_argument("shards must be >= 1");
  if (cfg_.impl != AdjCacheImpl::Qsbr) {
    if (cfg_.granularity == AdjGranularity::Node)
      node_cache_ = make_cache<AdjList>(cfg_);
    else
      block_cache_ = make_cache<Block>(cfg_);
  }

  // Cache counters live inside the caches (under their locks); exported at scrape time. Hits and
  // coalesced waits are summed per request instead (see the header).
  auto adj = [this](auto field) { return [this, field] { return static_cast<double>(adj_stats().*field); }; };
  m.counter_fn("graphion_adj_cache_total", "Adjacency cache lookups", [this] { return static_cast<double>(adj_hits_.value()); },
               obs::Registry::label(kResult, "hit"));
  m.counter_fn("graphion_adj_cache_total", "Adjacency cache lookups", adj(&CacheStats::misses), obs::Registry::label(kResult, "miss"));
  m.counter_fn("graphion_adj_cache_loads_total", "Misses that ran a DB load", adj(&CacheStats::loads));
  m.counter_fn("graphion_adj_cache_coalesced_total", "Misses served by another request's in-flight load",
               [this] { return static_cast<double>(adj_coalesced_.value()); });
  m.counter_fn("graphion_adj_cache_promotions_total", "LRU moves to the head", adj(&CacheStats::promotions));
  m.counter_fn("graphion_adj_cache_evictions_total", "Evictions", adj(&CacheStats::evictions));
  m.counter_fn("graphion_adj_cache_invalidations_total", "Entries invalidated by updates", adj(&CacheStats::invalidations));
  m.counter_fn("graphion_adj_cache_stale_rejects_total", "Fills rejected by the epoch check", adj(&CacheStats::stale_rejects));
  m.gauge_fn("graphion_adj_cache_entries", "Entries currently cached", [this] { return static_cast<double>(adj_stats().size); });
  m.gauge_fn("graphion_adj_cache_capacity", "Configured capacity (entries)", [this] { return static_cast<double>(adj_stats().capacity); });
  m.gauge_fn("graphion_adj_cache_unit_nodes", "Nodes per adjacency-cache entry (1 = per-node, 128 = block)",
             [this] { return static_cast<double>(adj_unit_nodes()); });
  // QSBR (stage 7): retired-but-not-yet-freed memory and reclamation progress.
  m.gauge_fn("graphion_qsbr_retired_bytes", "Bytes retired, waiting for a grace period",
             [this] { return static_cast<double>(qsbr_.stats().retired_bytes_now); });
  m.gauge_fn("graphion_qsbr_retired_bytes_max", "Peak retired bytes", [this] { return static_cast<double>(qsbr_.stats().max_retired_bytes); });
  m.counter_fn("graphion_qsbr_freed_total", "Retired values freed after their grace period",
               [this] { return static_cast<double>(qsbr_.stats().freed_total); });
  m.counter_fn("graphion_qsbr_budget_bypasses_total", "Fills not cached because the retire budget was exhausted",
               [this] { return static_cast<double>(qsbr_budget_bypasses()); });
  auto rc = [this](auto field) { return [this, field] { return static_cast<double>(routes_.stats().*field); }; };
  m.counter_fn("graphion_route_cache_total", "Route cache lookups", rc(&RouteCache::Stats::hits), obs::Registry::label(kResult, "hit"));
  m.counter_fn("graphion_route_cache_total", "Route cache lookups", rc(&RouteCache::Stats::misses), obs::Registry::label(kResult, "miss"));
  m.counter_fn("graphion_route_cache_total", "Route cache lookups", rc(&RouteCache::Stats::stale), obs::Registry::label(kResult, "stale"));
  m.counter_fn("graphion_route_cache_evictions_total", "CLOCK evictions", rc(&RouteCache::Stats::evictions));
  m.gauge_fn("graphion_route_cache_entries", "Routes currently cached", [this] { return static_cast<double>(routes_.stats().size); });
  m.gauge_fn("graphion_graph_epoch", "Route-cache epoch (bumped by every update)", [this] { return static_cast<double>(routes_.epoch()); });
}

RouteService::~RouteService() { stop_tailer(); }

void RouteService::init() {
  auto lease = db_.acquire(std::chrono::seconds(10));
  if (!lease) throw std::runtime_error("init: no DB connection");
  meta_ = graph_store::load_meta(**lease);
  // Catch-up on (re)start: the caches are empty, so every committed change is already reflected in
  // what they will load. Start applying from the committed epoch.
  const std::uint64_t committed = graph_store::committed_epoch(**lease);
  last_committed_seen_.store(committed, std::memory_order_relaxed);
  routes_.advance_epoch(committed);
  publish_applied(committed);
  last_poll_ns_.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
  if (cfg_.tailer && !tailer_.joinable()) tailer_ = std::thread([this] { tailer_loop(); });
  if (cfg_.impl == AdjCacheImpl::Qsbr && !qsbr_node_ && !qsbr_block_) {
    QsbrCacheOptions o;
    o.capacity = cfg_.adj_entries;
    o.coalesce_misses = cfg_.coalesce_misses;
    o.epoch_checked_fills = cfg_.epoch_checked_fills;
    o.retire_budget_bytes = cfg_.qsbr_retire_budget_bytes;
    if (cfg_.granularity == AdjGranularity::Node) {
      o.keys = meta_.node_count;
      qsbr_node_ = std::make_unique<QsbrCache<AdjList>>(qsbr_, o);
    } else {
      o.keys = block_count(meta_.node_count, cfg_.block_shift);
      qsbr_block_ = std::make_unique<QsbrCache<Block>>(qsbr_, o);
    }
  }
}

CacheStats RouteService::adj_stats() const {
  if (node_cache_) return node_cache_->stats();
  if (block_cache_) return block_cache_->stats();
  if (qsbr_node_) return qsbr_node_->stats();
  if (qsbr_block_) return qsbr_block_->stats();
  return {};  // QSBR before init()
}

std::uint64_t RouteService::qsbr_budget_bypasses() const {
  if (qsbr_node_) return qsbr_node_->budget_bypasses();
  if (qsbr_block_) return qsbr_block_->budget_bypasses();
  return 0;
}

UnitCache<AdjList>& RouteService::node_cache() {
  if (!node_cache_) throw std::logic_error("node_cache(): needs node granularity with the global or sharded cache");
  return *node_cache_;
}

UnitCache<Block>& RouteService::block_cache() {
  if (!block_cache_) throw std::logic_error("block_cache(): needs block granularity with the global or sharded cache");
  return *block_cache_;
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
  if (cfg_.impl == AdjCacheImpl::Qsbr && !qsbr_node_ && !qsbr_block_) throw std::logic_error("route(): call init() first");
  // The epoch is read BEFORE the search: if an update lands during the search, the result carries
  // the older epoch and RouteCache::put drops it instead of caching a possibly outdated route.
  out.epoch = routes_.epoch();

  // A DB connection is borrowed lazily, on the first adjacency miss, and held for the rest of the
  // search (one search = one thread = one connection; no per-miss pool round trip).
  std::optional<DbPool::Lease> lease;
  auto with_conn = [&](auto&& fn) {
    if (!lease) {
      auto got = db_.acquire(std::chrono::milliseconds(cfg_.db_acquire_timeout_ms));
      if (!got) throw std::runtime_error("no database connection available");
      lease = std::move(*got);
    }
    try {
      return fn(**lease);
    } catch (const mysql::Error&) {
      // A dead connection goes back to the pool marked broken, which destroys it.
      if ((*lease)->broken()) lease.reset();
      throw;
    }
  };
  const std::uint32_t shift = cfg_.block_shift;
  const std::uint32_t n = meta_.node_count;
  auto load_rows = [&](std::uint32_t b) {
    const std::uint32_t first = b << shift;
    const std::uint32_t count = std::min<std::uint32_t>(1u << shift, n - first);
    auto rows = with_conn([&](mysql::Connection& c) { return graph_store::load_block_rows(c, first, count); });
    return std::make_tuple(first, count, std::move(rows));
  };

  SearchStats st;
  AdjacencyCounters ac;
  std::shared_ptr<RouteResult> result;
  if (node_cache_) {
    CachingAdjacency adj(*node_cache_, [&](std::uint32_t node) {
      return with_conn([&](mysql::Connection& c) { return graph_store::load_adjacency(c, node); });
    });
    adj.after_load_hook = after_load_hook;
    result = std::make_shared<RouteResult>(dijkstra(n, src, dst, adj, &st));
    ac = adj.counters;
  } else if (block_cache_) {
    BlockAdjacency adj(
        *block_cache_,
        [&](std::uint32_t b) {
          auto [first, count, rows] = load_rows(b);
          return Block::build(b, first, count, rows);
        },
        shift);
    adj.after_load_hook = after_load_hook;
    result = std::make_shared<RouteResult>(dijkstra(n, src, dst, adj, &st));
    ac = adj.counters;
  } else {
    // QSBR: raw pointers are valid only inside this online section, which covers the whole search;
    // nothing pointing into the cache escapes it (the route result holds node ids, not edges).
    QsbrDomain::Guard online(qsbr_);
    if (qsbr_block_) {
      QsbrAdjacency<Block> adj(
          *qsbr_block_,
          [&](std::uint32_t b) {
            auto [first, count, rows] = load_rows(b);
            return Block::build_raw(b, first, count, rows);
          },
          shift);
      adj.after_load_hook = after_load_hook;
      result = std::make_shared<RouteResult>(dijkstra(n, src, dst, adj, &st));
      ac = adj.counters;
    } else {
      QsbrAdjacency<AdjList> adj(
          *qsbr_node_,
          [&](std::uint32_t node) {
            return new AdjList(with_conn([&](mysql::Connection& c) { return graph_store::load_adjacency(c, node); }));
          },
          0);
      adj.after_load_hook = after_load_hook;
      result = std::make_shared<RouteResult>(dijkstra(n, src, dst, adj, &st));
      ac = adj.counters;
    }
  }
  result->epoch = out.epoch;
  out.total_us = us_since(t0);
  out.db_us = ac.load_us;
  out.search_us = out.total_us - ac.load_us;
  out.adj_lookups = ac.lookups;
  out.adj_hits = ac.hits;
  out.adj_misses = ac.misses;
  out.units_touched = ac.units_touched;
  out.rejected_fills = ac.rejected_fills;
  out.coalesced = ac.coalesced;

  req_miss_.inc();
  if (!result->found) req_notfound_.inc();
  db_adj_queries_.inc(ac.misses);
  adj_hits_.inc(ac.hits);
  adj_coalesced_.inc(ac.coalesced);
  route_seconds_.observe(out.total_us / 1e6);
  search_seconds_.observe(out.search_us / 1e6);
  db_adj_seconds_.observe(out.db_us / 1e6);
  settled_nodes_.observe(st.settled);
  units_touched_.observe(ac.units_touched);
  db_queries_per_route_.observe(ac.misses);

  out.route = result;
  if (cfg_.route_cache) routes_.put(src, dst, out.route);
  return out;
}

UpdateBatchResult RouteService::apply_updates(const std::vector<EdgeUpdate>& updates, bool wait) {
  UpdateBatchResult r;
  {
    auto lease = db_.acquire(std::chrono::milliseconds(cfg_.db_acquire_timeout_ms));
    if (!lease) throw std::runtime_error("no database connection available");
    r = graph_store::apply_updates(**lease, updates);  // committed when this returns
  }
  std::uint64_t found = 0;
  for (const auto& x : r.results) found += x.found ? 1 : 0;
  if (found == 0) return r;
  updates_.inc(found);
  // No invalidation here: this process's tailer applies the change like any other server's would.
  kick_tailer();
  if (wait) {
    if (!cfg_.tailer) tail_once();  // no tailer thread (tests): apply it ourselves
    wait_applied(r.epoch, std::chrono::seconds(2));
  }
  return r;
}

EdgeUpdateResult RouteService::update_edge(const EdgeUpdate& u, bool wait) { return apply_updates({u}, wait).results[0]; }

bool RouteService::wait_applied(std::uint64_t e, std::chrono::milliseconds timeout) {
  if (applied_epoch() >= e) return true;
  kick_tailer();  // the change may be remote and not yet polled: look now instead of next interval
  std::unique_lock lk(applied_mu_);
  return applied_cv_.wait_for(lk, timeout, [&] { return applied_.load(std::memory_order_acquire) >= e; });
}

void RouteService::invalidate_unit(std::uint32_t src) {
  // Only src's OUT-edges changed: its node entry, or its block.
  const std::uint32_t b = block_of(src, cfg_.block_shift);
  if (node_cache_) node_cache_->invalidate(src);
  if (block_cache_) block_cache_->invalidate(b);
  if (qsbr_node_) qsbr_node_->invalidate(src);
  if (qsbr_block_) qsbr_block_->invalidate(b);
}

void RouteService::publish_applied(std::uint64_t seq) {
  {
    std::lock_guard lk(applied_mu_);
    // Release: a reader that sees applied_seq = s also sees every invalidation up to s.
    if (seq > applied_.load(std::memory_order_relaxed)) applied_.store(seq, std::memory_order_release);
  }
  applied_cv_.notify_all();
}

std::size_t RouteService::tail_once() {
  std::lock_guard tl(tail_mu_);
  std::vector<ChangeRow> rows;
  std::uint64_t applied = applied_epoch(), upto = 0;
  {
    auto lease = db_.acquire(std::chrono::seconds(1));
    if (!lease) throw std::runtime_error("tailer: no database connection available");
    const std::uint64_t committed = graph_store::committed_epoch(**lease);
    last_committed_seen_.store(committed, std::memory_order_relaxed);
    last_poll_ns_.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    if (committed <= applied) return 0;
    // Every seq <= committed is committed (writers serialise and bump the epoch in the same
    // transaction), so the range (applied, upto] is complete.
    upto = std::min(committed, applied + cfg_.tail_max_seqs);
    rows = graph_store::read_changes(**lease, applied, upto);
  }  // connection back to the pool before touching the caches
  const auto now_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  std::uint64_t expect = applied + 1;
  for (std::size_t i = 0; i < rows.size();) {
    const std::uint64_t s = rows[i].seq;
    if (s != expect) gaps_.inc(s - expect);  // cannot happen with serialised writers; counted, not hidden
    for (; i < rows.size() && rows[i].seq == s; ++i) {
      invalidate_unit(rows[i].src_node);  // after the commit, as stage 3 requires
      tailer_lag_.observe(static_cast<double>(std::max<std::int64_t>(0, now_ms - rows[i].created_ms)) / 1000.0);
      rows_applied_.inc();
    }
    routes_.advance_epoch(s);  // every route computed before s is now stale
    publish_applied(s);        // after the invalidations (release)
    seqs_applied_.inc();
    expect = s + 1;
  }
  if (expect <= upto) {  // seqs without rows: would be a gap; do not stall forever on it
    gaps_.inc(upto - expect + 1);
    routes_.advance_epoch(upto);
    publish_applied(upto);
  }
  return rows.size();
}

double RouteService::tailer_last_poll_age_seconds() const {
  const auto then = last_poll_ns_.load(std::memory_order_relaxed);
  if (then == 0) return 0;
  return static_cast<double>(std::chrono::steady_clock::now().time_since_epoch().count() - then) / 1e9;
}

void RouteService::kick_tailer() {
  {
    std::lock_guard lk(kick_mu_);
    kicked_ = true;
  }
  kick_cv_.notify_one();
}

void RouteService::tailer_loop() {
  mysql::ensure_thread_init();
  while (!stop_.load(std::memory_order_acquire)) {
    bool failed = false;
    try {
      tail_once();
    } catch (const std::exception&) {
      tailer_errors_.inc();  // e.g. DB briefly unreachable: retry next interval; /readyz shows the age
      failed = true;
    }
    const bool more = !failed && last_committed_seen_.load(std::memory_order_relaxed) > applied_epoch();
    if (more) continue;  // a full batch: keep going (never spins on errors)
    std::unique_lock lk(kick_mu_);
    kick_cv_.wait_for(lk, cfg_.tail_interval, [&] { return kicked_ || stop_.load(std::memory_order_acquire); });
    kicked_ = false;
  }
}

void RouteService::stop_tailer() {
  {
    std::lock_guard lk(kick_mu_);
    stop_.store(true, std::memory_order_release);
  }
  kick_cv_.notify_all();
  if (tailer_.joinable()) tailer_.join();
}

std::optional<std::uint32_t> RouteService::node_by_osm(std::int64_t osm_id) {
  auto lease = db_.acquire(std::chrono::milliseconds(cfg_.db_acquire_timeout_ms));
  if (!lease) throw std::runtime_error("no database connection available");
  return graph_store::node_by_osm(**lease, osm_id);
}

void RouteService::clear_adj_cache() {
  if (node_cache_) node_cache_->clear();
  if (block_cache_) block_cache_->clear();
  if (qsbr_node_) qsbr_node_->clear();
  if (qsbr_block_) qsbr_block_->clear();
  qsbr_.reclaim();
}

void RouteService::clear_caches() {
  clear_adj_cache();
  routes_.clear();
}

}  // namespace graphion
