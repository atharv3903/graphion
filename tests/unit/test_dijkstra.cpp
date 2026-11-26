#include <gtest/gtest.h>

#include <random>

#include "graph/oracle.h"
#include "ingest/build_graph.h"
#include "search/adjacency.h"
#include "search/dijkstra.h"

using namespace graphion;

namespace {
const std::string kFixture = std::string(GRAPHION_SOURCE_DIR) + "/tests/fixtures/tiny.osm";

// Random strongly connected-ish graph: a ring (guarantees connectivity) plus random chords.
CsrGraph random_graph(std::uint32_t n, std::uint32_t extra, std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::uint32_t> node(0, n - 1), len(1, 500);
  std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> out(n);
  for (std::uint32_t u = 0; u < n; ++u) out[u].push_back({(u + 1) % n, len(rng)});
  for (std::uint32_t i = 0; i < extra; ++i) {
    const auto u = node(rng), v = node(rng);
    if (u != v) out[u].push_back({v, len(rng)});
  }
  CsrGraph g;
  g.n = n;
  g.lat_e7.assign(n, 0);
  g.lon_e7.assign(n, 0);
  g.osm_id.resize(n);
  g.first_out.push_back(0);
  for (std::uint32_t u = 0; u < n; ++u) {
    g.osm_id[u] = u;
    for (auto [v, l] : out[u]) {
      g.dst.push_back(v);
      g.length_m.push_back(l);
      g.speed_kmph.push_back(36);
    }
    g.first_out.push_back(static_cast<std::uint32_t>(g.dst.size()));
  }
  g.m = static_cast<std::uint32_t>(g.dst.size());
  g.validate();
  return g;
}
}  // namespace

TEST(Dijkstra, MatchesOracleOnRandomGraphs) {
  for (std::uint64_t seed = 1; seed <= 5; ++seed) {
    const auto g = random_graph(500, 1500, seed);
    CsrAdjacency adj(g);
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<std::uint32_t> node(0, g.n - 1);
    for (int i = 0; i < 200; ++i) {
      const auto s = node(rng), t = node(rng);
      const auto r = dijkstra(g.n, s, t, adj);
      ASSERT_TRUE(r.found);
      ASSERT_EQ(r.cost_ms, oracle::shortest_cost(g, s, t)) << "seed " << seed << " " << s << "->" << t;
      ASSERT_EQ(r.path.front(), s);
      ASSERT_EQ(r.path.back(), t);
    }
  }
}

TEST(Dijkstra, PathIsConsistentWithItsCost) {
  const auto g = random_graph(300, 900, 9);
  CsrAdjacency adj(g);
  const auto r = dijkstra(g.n, 3, 250, adj);
  ASSERT_TRUE(r.found);
  // Walking the returned path edge by edge must add up to the reported cost and length.
  std::uint64_t cost = 0, len = 0;
  for (std::size_t i = 0; i + 1 < r.path.size(); ++i) {
    std::uint32_t best = UINT32_MAX, best_len = 0;
    for (auto e = g.out_begin(r.path[i]); e < g.out_end(r.path[i]); ++e)
      if (g.dst[e] == r.path[i + 1] && g.cost_ms(e) < best) {
        best = g.cost_ms(e);
        best_len = g.length_m[e];
      }
    ASSERT_NE(best, UINT32_MAX) << "path uses a non-existent edge";
    cost += best;
    len += best_len;
  }
  EXPECT_EQ(cost, r.cost_ms);
  EXPECT_EQ(len, r.length_m);
}

TEST(Dijkstra, EarlyTerminationSettlesFewerNodes) {
  const auto g = random_graph(2000, 6000, 3);
  CsrAdjacency adj(g);
  SearchStats st;
  const auto r = dijkstra(g.n, 0, 1, adj, &st);  // 1 is adjacent to 0 on the ring
  ASSERT_TRUE(r.found);
  EXPECT_LT(st.settled, g.n / 4);  // stopped long before exploring the whole graph
}

TEST(Dijkstra, SourceEqualsDestinationAndUnreachable) {
  const auto g = random_graph(10, 0, 1);
  CsrAdjacency adj(g);
  const auto same = dijkstra(g.n, 4, 4, adj);
  EXPECT_TRUE(same.found);
  EXPECT_EQ(same.cost_ms, 0u);
  EXPECT_EQ(same.path.size(), 1u);
  EXPECT_FALSE(dijkstra(g.n, 4, 99, adj).found);  // out of range

  // One-way edge only: 1 reachable from 0, 0 not reachable from 1.
  CsrGraph h;
  h.n = 2;
  h.m = 1;
  h.lat_e7 = {0, 0};
  h.lon_e7 = {0, 0};
  h.osm_id = {0, 1};
  h.first_out = {0, 1, 1};
  h.dst = {1};
  h.length_m = {10};
  h.speed_kmph = {36};
  CsrAdjacency ha(h);
  EXPECT_TRUE(dijkstra(2, 0, 1, ha).found);
  EXPECT_FALSE(dijkstra(2, 1, 0, ha).found);
}

TEST(Dijkstra, WorkspaceReuseAcrossManyQueries) {
  // Thousands of queries on one thread must not leak state between queries (generation stamps).
  const auto g = random_graph(200, 400, 11);
  CsrAdjacency adj(g);
  std::mt19937_64 rng(4);
  std::uniform_int_distribution<std::uint32_t> node(0, g.n - 1);
  for (int i = 0; i < 5000; ++i) {
    const auto s = node(rng), t = node(rng);
    ASSERT_EQ(dijkstra(g.n, s, t, adj).cost_ms, oracle::shortest_cost(g, s, t));
  }
}

TEST(Dijkstra, FixtureMatchesOracle) {
  const auto g = ingest::ingest_osm_file(kFixture).graph;
  CsrAdjacency adj(g);
  for (std::uint32_t s = 0; s < g.n; ++s)
    for (std::uint32_t t = 0; t < g.n; ++t) EXPECT_EQ(dijkstra(g.n, s, t, adj).cost_ms, oracle::shortest_cost(g, s, t));
}
