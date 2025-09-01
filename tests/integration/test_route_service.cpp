// RouteService against MySQL (database graphion_test, loaded with the tiny fixture):
// routes equal the oracle; updates change routes correctly and invalidate both cache tiers.

#include <gtest/gtest.h>

#include <filesystem>
#include <map>

#include "graph/oracle.h"
#include "ingest/build_graph.h"
#include "ingest/db_loader.h"
#include "ingest/export.h"
#include "service/route_service.h"
#include "test_env.h"

using namespace graphion;

namespace {

struct Fixture {
  ingest::IngestResult res;
  mysql::ConnParams params;
};

// Ingest the fixture and (re)load it into graphion_test.
Fixture load_fixture() {
  Fixture f;
  f.res = ingest::ingest_osm_file(std::string(GRAPHION_SOURCE_DIR) + "/tests/fixtures/tiny.osm");
  const auto dir = std::filesystem::temp_directory_path() / "graphion_route_test";
  std::filesystem::create_directories(dir);
  ingest::write_nodes_tsv(f.res.graph, (dir / "nodes.tsv").string());
  ingest::write_edges_tsv(f.res.graph, (dir / "edges.tsv").string());
  ingest::write_edges_v1_tsv(f.res.graph, f.res.edge_origin, (dir / "edges_v1.tsv").string());
  f.params = testenv::params();
  f.params.database = "graphion_test";
  auto lp = f.params;
  lp.local_infile = true;
  mysql::Connection c(lp);
  ingest::load_graph_into_db(c, std::string(GRAPHION_SOURCE_DIR) + "/sql/schema_v2.sql", dir.string(), f.res.graph, 10);
  return f;
}

std::uint32_t id_of(const CsrGraph& g, std::int64_t osm) {
  for (std::uint32_t v = 0; v < g.n; ++v)
    if (g.osm_id[v] == osm) return v;
  return kNoNode;
}

// Copy of g with edge e's speed changed (or removed if closed), for the oracle.
CsrGraph modified(const CsrGraph& g, std::uint32_t e, std::optional<std::uint32_t> speed, bool closed) {
  CsrGraph h = g;
  if (speed) h.speed_kmph[e] = static_cast<std::uint8_t>(*speed);
  if (closed) {
    h.dst.erase(h.dst.begin() + e);
    h.length_m.erase(h.length_m.begin() + e);
    h.speed_kmph.erase(h.speed_kmph.begin() + e);
    for (std::uint32_t v = 0; v < h.n; ++v)
      if (h.first_out[v + 1] > e) --h.first_out[v + 1];
    --h.m;
  }
  return h;
}

}  // namespace

TEST(RouteService, AllPairsMatchOracleAndCachesWork) {
  REQUIRE_DB();
  auto f = load_fixture();
  const auto& g = f.res.graph;
  DbPool db(f.params, 2);
  obs::Registry m;
  RouteService svc(db, {}, m);
  svc.init();
  ASSERT_EQ(svc.node_count(), g.n);

  for (std::uint32_t s = 0; s < g.n; ++s)
    for (std::uint32_t t = 0; t < g.n; ++t) {
      const auto o = svc.route(s, t);
      ASSERT_TRUE(o.route->found);
      EXPECT_EQ(o.route->cost_ms, oracle::shortest_cost(g, s, t)) << s << "->" << t;
      EXPECT_FALSE(o.route_cache_hit);
    }
  // Second pass: every route comes from tier 1, no DB reads at all.
  const auto before = svc.adj_cache().stats().misses;
  for (std::uint32_t s = 0; s < g.n; ++s)
    for (std::uint32_t t = 0; t < g.n; ++t) EXPECT_TRUE(svc.route(s, t).route_cache_hit);
  EXPECT_EQ(svc.adj_cache().stats().misses, before);
  // With only 6 nodes, every adjacency list was read from MySQL exactly once.
  EXPECT_EQ(svc.adj_cache().stats().inserts, g.n);
  EXPECT_NE(m.render().find("graphion_db_adj_queries_total 6"), std::string::npos);
}

TEST(RouteService, UpdatesChangeRoutesAndInvalidateCaches) {
  REQUIRE_DB();
  auto f = load_fixture();
  const auto& g = f.res.graph;
  DbPool db(f.params, 2);
  obs::Registry m;
  RouteService svc(db, {}, m);
  svc.init();

  // Road 4 -> 10 has a detour if closed: 4 -> 11 -> (12) -> 10 around the roundabout.
  // (Closing 1 -> 3 would leave node 1 able to reach only 6: no detour, see the fixture's map.)
  const auto n1 = id_of(g, 4), n3 = id_of(g, 10);
  std::uint32_t e13 = kNoNode;
  for (auto e = g.out_begin(n1); e < g.out_end(n1); ++e)
    if (g.dst[e] == n3) e13 = e;
  ASSERT_NE(e13, kNoNode);

  const auto before = svc.route(n1, n3);
  EXPECT_EQ(before.route->cost_ms, oracle::shortest_cost(g, n1, n3));
  const auto epoch0 = svc.route_cache().epoch();

  // Slow the road down: the route's cost must follow the oracle on the modified graph.
  ASSERT_TRUE(svc.update_edge(EdgeUpdate{e13, 5u, std::nullopt}).found);
  EXPECT_EQ(svc.route_cache().epoch(), epoch0 + 1);
  const auto slow = svc.route(n1, n3);
  EXPECT_FALSE(slow.route_cache_hit);  // epoch bump discarded the cached route
  EXPECT_EQ(slow.route->cost_ms, oracle::shortest_cost(modified(g, e13, 5u, false), n1, n3));

  // Close it: the route must detour around the roundabout, matching the oracle.
  ASSERT_TRUE(svc.update_edge(EdgeUpdate{e13, std::nullopt, true}).found);
  const auto closed = svc.route(n1, n3);
  const auto expect = oracle::shortest_cost(modified(g, e13, std::nullopt, true), n1, n3);
  EXPECT_EQ(closed.route->cost_ms, expect);
  EXPECT_GT(closed.route->cost_ms, before.route->cost_ms);
  for (std::size_t i = 0; i + 1 < closed.route->path.size(); ++i)
    EXPECT_FALSE(closed.route->path[i] == n1 && closed.route->path[i + 1] == n3) << "route uses the closed road";

  EXPECT_FALSE(svc.update_edge(EdgeUpdate{999999, 10u, std::nullopt}).found);
  EXPECT_THROW(svc.update_edge(EdgeUpdate{e13, 0u, std::nullopt}), std::invalid_argument);
}
