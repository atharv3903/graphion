// route_bench: in-process routing benchmark over the real RouteService (same code as the server,
// no HTTP), to measure what each cache tier saves. The HTTP load generator comes in stage 4.
//
// Phases (same pair set A unless noted):
//   cold          both caches empty
//   warm_repeat   A again, both caches warm  -> the route cache answers repeats
//   warm_adj      A again, route cache cleared, adjacency cache kept warm -> tier 2 alone
//   warm_new      new pairs B, route cache cleared, adjacency warm -> tier 2 on unseen queries
// Per phase: routes/s, latency percentiles, DB adjacency queries per 1,000 routes, hit ratios.
// --verify K checks the first K computed routes against the in-memory oracle (graph.bin).

#include <CLI/CLI.hpp>
#include <fmt/format.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "config/config.h"
#include "graph/csr_graph.h"
#include "graph/oracle.h"
#include "obs/metrics.h"
#include "service/route_service.h"
#include "util/stats.h"

using namespace graphion;
using Clock = std::chrono::steady_clock;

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

struct PhaseResult {
  std::string name;
  double wall_s = 0;
  std::size_t routes = 0, route_hits = 0, not_found = 0;
  std::uint64_t adj_hits = 0, adj_misses = 0, settled = 0;
  LatencySummary latency_us;
  double db_us_total = 0;
};

PhaseResult run_phase(const std::string& name, RouteService& svc, const std::vector<Pair>& pairs, int threads) {
  PhaseResult pr;
  pr.name = name;
  std::atomic<std::size_t> next{0};
  std::mutex mu;
  std::vector<double> all_lat;
  const auto t0 = Clock::now();
  std::vector<std::thread> ts;
  for (int t = 0; t < threads; ++t) {
    ts.emplace_back([&] {
      mysql::ensure_thread_init();
      std::vector<double> lat;
      PhaseResult local;
      for (std::size_t i; (i = next.fetch_add(1)) < pairs.size();) {
        const auto o = svc.route(pairs[i].s, pairs[i].t);
        lat.push_back(o.total_us);
        local.routes++;
        local.route_hits += o.route_cache_hit;
        local.not_found += !o.route->found;
        local.adj_hits += o.adj_hits;
        local.adj_misses += o.adj_misses;
        local.settled += o.route_cache_hit ? 0 : o.route->settled;
        local.db_us_total += o.db_us;
      }
      std::lock_guard lk(mu);
      all_lat.insert(all_lat.end(), lat.begin(), lat.end());
      pr.routes += local.routes;
      pr.route_hits += local.route_hits;
      pr.not_found += local.not_found;
      pr.adj_hits += local.adj_hits;
      pr.adj_misses += local.adj_misses;
      pr.settled += local.settled;
      pr.db_us_total += local.db_us_total;
    });
  }
  for (auto& t : ts) t.join();
  pr.wall_s = std::chrono::duration<double>(Clock::now() - t0).count();
  pr.latency_us = summarize(std::move(all_lat));
  return pr;
}

std::string to_json(const PhaseResult& p) {
  const double computed = static_cast<double>(p.routes - p.route_hits);
  const double lookups = static_cast<double>(p.adj_hits + p.adj_misses);
  return fmt::format(
      R"({{"phase":"{}","routes":{},"wall_s":{:.3f},"routes_per_s":{:.1f},"route_cache_hits":{},"not_found":{},)"
      R"("db_adj_queries":{},"db_queries_per_1k_routes":{:.1f},"adj_hit_ratio":{:.4f},)"
      R"("mean_settled_per_computed_route":{:.1f},"mean_db_ms_per_computed_route":{:.3f},"latency_us":{}}})",
      p.name, p.routes, p.wall_s, static_cast<double>(p.routes) / p.wall_s, p.route_hits, p.not_found, p.adj_misses,
      1000.0 * static_cast<double>(p.adj_misses) / static_cast<double>(p.routes),
      lookups > 0 ? static_cast<double>(p.adj_hits) / lookups : 0.0,
      computed > 0 ? static_cast<double>(p.settled) / computed : 0.0,
      computed > 0 ? p.db_us_total / computed / 1000.0 : 0.0, to_json(p.latency_us));
}

}  // namespace

int main(int argc, char** argv) {
  std::string dir = "graph_out";
  std::size_t pairs_n = 1000, adj_entries = 2048, route_entries = 65536;
  int threads = 8, verify = 50;
  std::uint64_t seed = 42;
  bool no_route_cache = false;
  std::string granularity = "block";
  CLI::App app{"route_bench: in-process routing benchmark (cold vs warm caches)"};
  app.add_option("--adj-granularity", granularity, "block (default) or node (v1)")->check(CLI::IsMember({"block", "node"}));
  app.add_option("--dir", dir, "Directory with graph.bin (oracle and node count check)");
  app.add_option("--pairs", pairs_n, "Routes per phase");
  app.add_option("--threads", threads, "Concurrent routing threads");
  app.add_option("--adj-entries", adj_entries, "Adjacency cache capacity");
  app.add_option("--route-entries", route_entries, "Route cache capacity");
  app.add_flag("--no-route-cache", no_route_cache, "Disable the route cache");
  app.add_option("--verify", verify, "Routes checked against the oracle");
  app.add_option("--seed", seed, "Pair generator seed");
  CLI11_PARSE(app, argc, argv);

  ServerConfig cfg;
  cfg.db.user = "graphion";
  cfg.db.database = "graphion";
  cfg.db.port = 3307;
  apply_env(cfg);

  try {
    mysql::library_init();
    const auto g = load_graph(dir + "/graph.bin");
    DbPool db(cfg.db, static_cast<std::size_t>(threads) + 2);
    obs::Registry metrics;
    RouteServiceConfig scfg;
    scfg.granularity = granularity == "node" ? AdjGranularity::Node : AdjGranularity::Block;
    scfg.adj_entries = adj_entries;
    scfg.route_entries = route_entries;
    scfg.route_cache = !no_route_cache;
    RouteService svc(db, scfg, metrics);
    svc.init();
    if (svc.meta().checksum != g.checksum() || svc.node_count() != g.n) {
      std::fprintf(stderr, "route_bench: the database holds a different graph than %s/graph.bin\n", dir.c_str());
      return 1;
    }

    // Correctness first: computed routes must match the oracle exactly.
    {
      const auto vp = make_pairs(g.n, static_cast<std::size_t>(verify), seed + 99);
      int mismatches = 0;
      for (const auto& p : vp) {
        const auto o = svc.route(p.s, p.t);
        const auto expect = oracle::shortest_cost(g, p.s, p.t);
        if (!o.route->found || o.route->cost_ms != expect) ++mismatches;
      }
      std::fprintf(stderr, "verify: %d routes vs oracle, %d mismatches\n", verify, mismatches);
      if (mismatches) return 3;
    }

    const auto A = make_pairs(g.n, pairs_n, seed);
    const auto B = make_pairs(g.n, pairs_n, seed + 1);
    std::vector<PhaseResult> res;
    svc.clear_caches();
    res.push_back(run_phase("cold", svc, A, threads));
    res.push_back(run_phase("warm_repeat", svc, A, threads));
    svc.route_cache().clear();
    res.push_back(run_phase("warm_adj", svc, A, threads));
    svc.route_cache().clear();
    res.push_back(run_phase("warm_new", svc, B, threads));

    const auto st = svc.adj_stats();
    std::printf("{\"config\":{\"pairs\":%zu,\"threads\":%d,\"adj_entries\":%zu,\"route_cache\":%s,\"graph_nodes\":%u},\n",
                pairs_n, threads, adj_entries, no_route_cache ? "false" : "true", g.n);
    std::printf(" \"verified_routes\":%d,\n \"phases\":[\n", verify);
    for (std::size_t i = 0; i < res.size(); ++i) std::printf("  %s%s\n", to_json(res[i]).c_str(), i + 1 < res.size() ? "," : "");
    std::printf(" ],\n \"adj_cache_final\":{\"size\":%zu,\"evictions\":%llu,\"stale_rejects\":%llu}}\n", st.size,
                static_cast<unsigned long long>(st.evictions), static_cast<unsigned long long>(st.stale_rejects));
  } catch (const std::exception& e) {
    std::fprintf(stderr, "route_bench: %s\n", e.what());
    return 1;
  }
  mysql::library_end();
  return 0;
}
