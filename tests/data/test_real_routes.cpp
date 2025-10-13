// RouteService on the real IITB graph in the `graphion` database vs the oracle on graph_out/graph.bin.
// Skipped unless MySQL is configured and holds exactly that graph (checksum match).

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <random>
#include <thread>
#include <vector>

#include "config/config.h"
#include "graph/oracle.h"
#include "service/route_service.h"

using namespace graphion;

namespace {

// 150 random routes must equal the oracle exactly. Returns false if skipped.
void check_routes(RouteServiceConfig scfg, int count) {
  const std::string bin = std::string(GRAPHION_SOURCE_DIR) + "/graph_out/graph.bin";
  const char* pw = std::getenv("GRAPHION_DB_PASSWORD");
  if (!pw || !*pw || !std::filesystem::exists(bin)) GTEST_SKIP() << "needs MySQL env and graph_out/graph.bin";
  ServerConfig cfg;
  cfg.db.user = "graphion";
  cfg.db.database = "graphion";
  cfg.db.port = 3307;
  apply_env(cfg);
  const auto g = load_graph(bin);
  DbPool db(cfg.db, 2);
  obs::Registry m;
  RouteService svc(db, scfg, m);
  svc.init();
  if (svc.meta().checksum != g.checksum()) GTEST_SKIP() << "database holds a different graph (run scripts/build_graph.sh)";

  std::mt19937_64 rng(77);
  std::uniform_int_distribution<std::uint32_t> pick(0, g.n - 1);
  for (int i = 0; i < count; ++i) {
    const auto s = pick(rng), t = pick(rng);
    const auto o = svc.route(s, t);
    ASSERT_TRUE(o.route->found);
    ASSERT_EQ(o.route->cost_ms, oracle::shortest_cost(g, s, t)) << s << "->" << t;
  }
}

}  // namespace

TEST(RealRoutes, RandomPairsMatchOracle) {
  // Per-node granularity with a cache that holds the whole graph: correctness, not cache behaviour
  // (with 2,048 per-node entries cold routes cost ~1 s each in a debug build).
  RouteServiceConfig scfg;
  scfg.granularity = AdjGranularity::Node;
  scfg.adj_entries = 1u << 15;
  check_routes(scfg, 150);
}

TEST(RealRoutes, BlockGranularityMatchesOracle) {
  RouteServiceConfig scfg;  // defaults: block granularity, 2,048 entries x 128 nodes
  check_routes(scfg, 150);
}

TEST(RealRoutes, TinyBlockCacheEvictsMidSearchAndStaysCorrect) {
  // 4 blocks = 512 nodes, far below one search's working set: blocks are evicted while the search
  // still needs them and reloaded. Results must not change.
  RouteServiceConfig scfg;
  scfg.adj_entries = 4;
  scfg.route_cache = false;
  check_routes(scfg, 60);
}

TEST(RealRoutes, EightThreadsThroughATinyShardedCoalescingCacheMatchTheOracle) {
  // Stage 6: 8 concurrent searches share a 16-block sharded cache (4 shards): evictions, sampled
  // promotion and coalesced misses all happen concurrently. Every route must equal the oracle.
  const std::string bin = std::string(GRAPHION_SOURCE_DIR) + "/graph_out/graph.bin";
  const char* pw = std::getenv("GRAPHION_DB_PASSWORD");
  if (!pw || !*pw || !std::filesystem::exists(bin)) GTEST_SKIP() << "needs MySQL env and graph_out/graph.bin";
  ServerConfig cfg;
  cfg.db.user = "graphion";
  cfg.db.database = "graphion";
  cfg.db.port = 3307;
  apply_env(cfg);
  const auto g = load_graph(bin);
  DbPool db(cfg.db, 10);
  obs::Registry m;
  RouteServiceConfig scfg;
  scfg.adj_entries = 16;
  scfg.shards = 4;
  scfg.route_cache = false;
  RouteService svc(db, scfg, m);
  svc.init();
  if (svc.meta().checksum != g.checksum()) GTEST_SKIP() << "database holds a different graph";
  std::atomic<int> mismatches{0};
  std::atomic<std::uint64_t> coalesced{0};
  std::vector<std::thread> ts;
  for (int t = 0; t < 8; ++t)
    ts.emplace_back([&, t] {
      mysql::ensure_thread_init();
      std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 500);
      std::uniform_int_distribution<std::uint32_t> pick(0, g.n - 1);
      for (int i = 0; i < 12; ++i) {
        const auto s = pick(rng), d = pick(rng);
        const auto o = svc.route(s, d);
        coalesced += o.coalesced;
        if (!o.route->found || o.route->cost_ms != oracle::shortest_cost(g, s, d)) ++mismatches;
      }
    });
  for (auto& th : ts) th.join();
  EXPECT_EQ(mismatches.load(), 0);
  RecordProperty("coalesced_misses", std::to_string(coalesced.load()));
}
