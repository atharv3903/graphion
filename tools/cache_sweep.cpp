// cache_sweep: stage 5's E2 — per-node vs block adjacency cache at EQUAL node capacity, in process,
// one thread, over the real RouteService + MySQL (route cache off, so every request is a search).
//
//   cache_sweep --granularity node|block --capacities 256,512,1024,2048 --mode shared|cold
//               [--dir graph_out --db-name graphion --routes 200 --warmup 100 --seed 42]
//
// Capacities are in NODES so both granularities get the same memory budget: node granularity uses
// C entries, block granularity ceil(C / 128) entries (16 blocks = 2,048 nodes = v1's cache).
//
// Modes:
//   shared  one cache for all routes (warm-up routes first): the steady state a server sees.
//           Reports DB queries per route, hit ratio, route time.
//   cold    the cache is cleared before every route: isolates what ONE search reuses from its own
//           loads. refetch = loads / distinct units touched. 1.0 = every unit loaded once; above 1,
//           the cache is smaller than the search's working set and evicts units it needs again
//           (thrashing). With per-node units refetch is always 1 (Dijkstra expands a node once).
//
// Single-threaded on purpose: the numbers describe the cache, not lock contention (stages 6-7).

#include <CLI/CLI.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "config/config.h"
#include "graph/csr_graph.h"
#include "graph/oracle.h"
#include "obs/metrics.h"
#include "service/route_service.h"
#include "util/stats.h"

using namespace graphion;

namespace {

struct Pair {
  std::uint32_t s, t;
};

std::vector<Pair> make_pairs(std::uint32_t n, std::size_t count, std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::uint32_t> pick(0, n - 1);
  std::vector<Pair> v;
  while (v.size() < count) {
    Pair p{pick(rng), pick(rng)};
    if (p.s != p.t) v.push_back(p);
  }
  return v;
}

std::vector<std::size_t> parse_list(const std::string& s) {
  std::vector<std::size_t> v;
  std::stringstream ss(s);
  for (std::string tok; std::getline(ss, tok, ',');) v.push_back(std::stoul(tok));
  return v;
}

std::string summary_json(std::vector<double> v) {
  const auto s = summarize(std::move(v));
  return fmt::format(R"({{"mean":{:.2f},"p50":{:.2f},"p90":{:.2f},"p99":{:.2f},"max":{:.2f}}})", s.mean, s.p50, s.p90, s.p99,
                     s.max);
}

}  // namespace

int main(int argc, char** argv) {
  std::string dir = "graph_out", db_name, granularity = "block", mode = "shared", caps = "2048", out;
  std::size_t routes = 200, warmup = 100;
  unsigned block_shift = kDefaultBlockShift;
  int verify = 20, threads = 1;
  std::uint64_t seed = 42;
  CLI::App app{"cache_sweep: per-node vs block adjacency cache at equal node capacity (E2)"};
  app.add_option("--dir", dir, "Directory with graph.bin (oracle, node count check)");
  app.add_option("--db-name", db_name, "MySQL database (default: GRAPHION_DB_NAME or graphion)");
  app.add_option("--granularity", granularity, "node|block")->check(CLI::IsMember({"node", "block"}));
  app.add_option("--block-shift", block_shift, "Nodes per block = 2^shift")->check(CLI::Range(0, 16));
  app.add_option("--capacities", caps, "Comma-separated capacities in NODES");
  app.add_option("--mode", mode, "shared|cold")->check(CLI::IsMember({"shared", "cold"}));
  app.add_option("--routes", routes, "Measured routes per capacity");
  app.add_option("--warmup", warmup, "Shared mode: routes run before measuring");
  app.add_option("--verify", verify, "Routes checked against the oracle per capacity");
  app.add_option("--seed", seed, "Pair seed (measured pairs; warm-up uses seed + 1)");
  app.add_option("--out", out, "Write JSON here instead of stdout");
  app.add_option("--threads", threads, "Shared mode: concurrent searches sharing the cache (default 1)")
      ->check(CLI::Range(1, 64));
  std::string impl = "qsbr";
  std::size_t shards = 16;
  bool no_sampled = false, no_coalesce = false;
  app.add_option("--impl", impl, "Tier-2 implementation: qsbr (default), sharded or global")->check(CLI::IsMember({"qsbr", "sharded", "global"}));
  app.add_option("--shards", shards, "Sharded: shard count")->check(CLI::Range(1, 1024));
  app.add_flag("--no-sampled-promotion", no_sampled, "Sharded: promote on every hit");
  app.add_flag("--no-coalesce", no_coalesce, "Sharded: no miss coalescing");
  CLI11_PARSE(app, argc, argv);
  if (threads > 1 && mode == "cold") {
    std::fprintf(stderr, "cache_sweep: --threads > 1 needs --mode shared (cold clears the cache per route)\n");
    return 2;
  }

  ServerConfig cfg;
  cfg.db.user = "graphion";
  cfg.db.database = "graphion";
  cfg.db.port = 3307;
  apply_env(cfg);
  if (!db_name.empty()) cfg.db.database = db_name;

  try {
    mysql::library_init();
    const auto g = load_graph(dir + "/graph.bin");
    DbPool db(cfg.db, static_cast<std::size_t>(threads) + 2);
    const auto measured = make_pairs(g.n, routes, seed);
    const auto warm = make_pairs(g.n, warmup, seed + 1);
    const auto check = make_pairs(g.n, static_cast<std::size_t>(verify), seed + 99);

    std::vector<std::string> rows;
    for (const std::size_t cap_nodes : parse_list(caps)) {
      RouteServiceConfig scfg;
      scfg.granularity = granularity == "node" ? AdjGranularity::Node : AdjGranularity::Block;
      scfg.block_shift = block_shift;
      const std::size_t unit = scfg.granularity == AdjGranularity::Node ? 1 : (std::size_t{1} << block_shift);
      scfg.adj_entries = (cap_nodes + unit - 1) / unit;
      scfg.route_cache = false;
      scfg.impl = impl == "global" ? AdjCacheImpl::Global : impl == "sharded" ? AdjCacheImpl::Sharded : AdjCacheImpl::Qsbr;
      scfg.shards = shards;
      scfg.sampled_promotion = !no_sampled;
      scfg.coalesce_misses = !no_coalesce;
      obs::Registry metrics;
      RouteService svc(db, scfg, metrics);
      svc.init();
      if (svc.meta().checksum != g.checksum() || svc.node_count() != g.n) {
        std::fprintf(stderr, "cache_sweep: database %s holds a different graph than %s/graph.bin\n",
                     cfg.db.database.c_str(), dir.c_str());
        return 1;
      }
      int mismatches = 0;
      for (const auto& p : check) {
        const auto o = svc.route(p.s, p.t);
        if (!o.route->found || o.route->cost_ms != oracle::shortest_cost(g, p.s, p.t)) ++mismatches;
      }
      if (mismatches) {
        std::fprintf(stderr, "cache_sweep: %d of %d routes differ from the oracle\n", mismatches, verify);
        return 3;
      }
      svc.clear_adj_cache();
      if (mode == "shared")
        for (const auto& p : warm) svc.route(p.s, p.t);

      const auto before = svc.adj_stats();
      std::vector<double> q, touched, refetch, ms, db_ms, settled;
      std::uint64_t sum_q = 0, sum_touched = 0, sum_hits = 0, sum_lookups = 0, sum_coalesced = 0;
      std::mutex mu;
      auto record = [&](const RouteOutcome& o) {
        std::lock_guard lk(mu);
        sum_hits += o.adj_hits;
        sum_lookups += o.adj_lookups;
        sum_coalesced += o.coalesced;
        q.push_back(o.adj_misses);
        touched.push_back(o.units_touched);
        refetch.push_back(o.units_touched ? static_cast<double>(o.adj_misses) / o.units_touched : 0.0);
        ms.push_back(o.total_us / 1000.0);
        db_ms.push_back(o.db_us / 1000.0);
        settled.push_back(o.route->settled);
        sum_q += o.adj_misses;
        sum_touched += o.units_touched;
      };
      const auto t_start = std::chrono::steady_clock::now();
      if (threads <= 1) {
        for (const auto& p : measured) {
          if (mode == "cold") svc.clear_adj_cache();
          record(svc.route(p.s, p.t));
        }
      } else {  // shared mode only (checked above): T searches in flight share one cache
        std::atomic<std::size_t> next{0};
        std::vector<std::thread> ts;
        for (int t = 0; t < threads; ++t)
          ts.emplace_back([&] {
            mysql::ensure_thread_init();
            for (std::size_t i; (i = next.fetch_add(1)) < measured.size();) record(svc.route(measured[i].s, measured[i].t));
          });
        for (auto& t : ts) t.join();
      }
      const double wall_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
      const auto after = svc.adj_stats();
      const double hit_ratio = sum_lookups ? static_cast<double>(sum_hits) / static_cast<double>(sum_lookups) : 0.0;
      const double routes_per_s = wall_s > 0 ? static_cast<double>(routes) / wall_s : 0.0;
      const std::size_t eff_shards = impl == "sharded" ? shards : 1;
      rows.push_back(fmt::format(
          R"({{"granularity":"{}","impl":"{}","shards":{},"sampled_promotion":{},"coalesce":{},"mode":"{}","threads":{},)"
          R"("capacity_nodes":{},"entries":{},"unit_nodes":{},"capacity_frac_of_graph":{:.4f},)"
          R"("routes":{},"wall_s":{:.3f},"routes_per_s":{:.1f},"db_queries_per_route":{},"db_queries_total":{},)"
          R"("coalesced_total":{},"units_touched_per_route":{},)"
          R"("refetch_total":{:.3f},"refetch_per_route":{},"adj_hit_ratio":{:.4f},"route_ms":{},"db_ms_per_route":{},)"
          R"("settled":{},"evictions":{},"promotions":{},"qsbr_max_retired_bytes":{},"qsbr_freed":{},)"
          R"("qsbr_budget_bypasses":{},"verified":{}}})",
          granularity, impl, eff_shards, impl == "sharded" && !no_sampled, impl != "global" && !no_coalesce, mode, threads,
          cap_nodes, scfg.adj_entries, unit, static_cast<double>(scfg.adj_entries * unit) / g.n, routes, wall_s, routes_per_s,
          summary_json(q), sum_q, sum_coalesced, summary_json(touched),
          sum_touched ? static_cast<double>(sum_q) / static_cast<double>(sum_touched) : 0.0, summary_json(refetch), hit_ratio,
          summary_json(ms), summary_json(db_ms), summary_json(settled), after.evictions - before.evictions,
          after.promotions - before.promotions, svc.qsbr_domain().stats().max_retired_bytes,
          svc.qsbr_domain().stats().freed_total, svc.qsbr_budget_bypasses(), verify));
      const auto qs = summarize(q);
      const auto ts = summarize(ms);
      std::fprintf(stderr,
                   "  %-5s %-7s sh=%-3zu thr=%-2d cap=%6zu (%5zu ent)  db_q/route mean=%8.1f  coalesced=%6llu  refetch=%6.3f  "
                   "hit=%.3f  %8.1f routes/s  p50=%8.2f ms p99=%8.2f ms\n",
                   granularity.c_str(), impl.c_str(), eff_shards, threads, cap_nodes, scfg.adj_entries, qs.mean,
                   static_cast<unsigned long long>(sum_coalesced),
                   sum_touched ? static_cast<double>(sum_q) / static_cast<double>(sum_touched) : 0.0, hit_ratio, routes_per_s,
                   ts.p50, ts.p99);
    }
    std::string all = "[\n";
    for (std::size_t i = 0; i < rows.size(); ++i) all += "  " + rows[i] + (i + 1 < rows.size() ? ",\n" : "\n");
    all += "]\n";
    if (out.empty())
      std::fputs(all.c_str(), stdout);
    else
      std::ofstream(out) << all;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "cache_sweep: %s\n", e.what());
    return 1;
  }
  mysql::library_end();
  return 0;
}
