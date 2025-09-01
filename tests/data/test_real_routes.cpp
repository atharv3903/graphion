// RouteService on the real IITB graph in the `graphion` database vs the oracle on graph_out/graph.bin.
// Skipped unless MySQL is configured and holds exactly that graph (checksum match).

#include <gtest/gtest.h>

#include <filesystem>
#include <random>

#include "config/config.h"
#include "graph/oracle.h"
#include "service/route_service.h"

using namespace graphion;

TEST(RealRoutes, RandomPairsMatchOracle) {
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
  // This test checks correctness, not cache behaviour: a cache that holds the whole graph keeps it
  // fast (with the default 2,048 entries, cold routes on this graph cost ~1 s each in a debug build).
  RouteServiceConfig scfg;
  scfg.adj_entries = 1u << 15;
  RouteService svc(db, scfg, m);
  svc.init();
  if (svc.meta().checksum != g.checksum()) GTEST_SKIP() << "database holds a different graph (run scripts/build_graph.sh)";

  std::mt19937_64 rng(77);
  std::uniform_int_distribution<std::uint32_t> pick(0, g.n - 1);
  for (int i = 0; i < 150; ++i) {
    const auto s = pick(rng), t = pick(rng);
    const auto o = svc.route(s, t);
    ASSERT_TRUE(o.route->found);
    ASSERT_EQ(o.route->cost_ms, oracle::shortest_cost(g, s, t)) << s << "->" << t;
  }
}
