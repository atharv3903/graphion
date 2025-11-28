// Stage 8 (#6): durable changelog epochs, against MySQL (database graphion_test, tiny fixture).
//   - concurrent writers produce a gapless, strictly ordered changelog (seq = epoch)
//   - two RouteService instances on one database ("two servers"): an update through A invalidates B
//   - a batch is one transaction and one epoch; unknown edges do not bump the epoch
//   - min_epoch waits; a restarted service catches up from the committed epoch

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <random>
#include <thread>
#include <vector>

#include "graph/oracle.h"
#include "ingest/build_graph.h"
#include "ingest/db_loader.h"
#include "ingest/export.h"
#include "service/route_service.h"
#include "test_env.h"

using namespace graphion;
using namespace std::chrono_literals;

namespace {

struct Fixture {
  ingest::IngestResult res;
  mysql::ConnParams params;
};

Fixture load_fixture() {
  Fixture f;
  f.res = ingest::ingest_osm_file(std::string(GRAPHION_SOURCE_DIR) + "/tests/fixtures/tiny.osm");
  const auto dir = std::filesystem::temp_directory_path() / "graphion_changelog_test";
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

// Copy of g with edge speeds changed (speed only; closing is covered by the route-service tests).
CsrGraph with_speeds(const CsrGraph& g, const std::vector<std::pair<std::uint32_t, std::uint32_t>>& edge_speed) {
  CsrGraph h = g;
  for (auto [e, s] : edge_speed) h.speed_kmph[e] = static_cast<std::uint8_t>(s);
  return h;
}

std::uint64_t scalar(mysql::Connection& c, const std::string& sql) {
  auto r = c.query(sql);
  std::uint64_t v = 0;
  while (r.next()) v = std::stoull(std::string(r.get(0).value_or("0")));
  return v;
}

RouteServiceConfig cfg_with_tailer(bool on) {
  RouteServiceConfig c;
  c.tailer = on;
  c.tail_interval = 20ms;
  return c;
}

}  // namespace

TEST(Changelog, ConcurrentWritersProduceAGaplessOrderedChangelog) {
  REQUIRE_DB();
  auto f = load_fixture();
  const auto& g = f.res.graph;
  constexpr int kThreads = 8, kEach = 20;
  std::vector<std::thread> ts;
  std::atomic<int> failures{0};
  for (int t = 0; t < kThreads; ++t)
    ts.emplace_back([&, t] {
      mysql::ensure_thread_init();
      mysql::Connection c(f.params);
      std::mt19937_64 rng(static_cast<std::uint64_t>(t));
      std::uniform_int_distribution<std::uint32_t> edge(0, g.m - 1), speed(10, 60);
      for (int i = 0; i < kEach; ++i) {
        const auto r = graph_store::update_edge(c, EdgeUpdate{edge(rng), speed(rng), std::nullopt});
        if (!r.found || r.epoch == 0) ++failures;
      }
    });
  for (auto& t : ts) t.join();
  EXPECT_EQ(failures.load(), 0);

  mysql::Connection c(f.params);
  const std::uint64_t n = kThreads * kEach;
  EXPECT_EQ(graph_store::committed_epoch(c), n);
  EXPECT_EQ(scalar(c, "SELECT COUNT(DISTINCT seq) FROM graph_changelog"), n);
  EXPECT_EQ(scalar(c, "SELECT MIN(seq) FROM graph_changelog"), 1u);
  EXPECT_EQ(scalar(c, "SELECT MAX(seq) FROM graph_changelog"), n);  // 1..n, every seq present: gapless

  // A tailer started from 0 applies every seq exactly once, in order.
  DbPool db(f.params, 2);
  obs::Registry m;
  RouteService svc(db, cfg_with_tailer(false), m);
  svc.init();  // catches up to the committed epoch (fresh caches)
  EXPECT_EQ(svc.applied_epoch(), n);
  EXPECT_NE(m.render().find("graphion_changelog_gaps_total 0\n"), std::string::npos);
}

TEST(Changelog, AnUpdateThroughOneServerInvalidatesAnotherServersCaches) {
  REQUIRE_DB();
  auto f = load_fixture();
  const auto& g = f.res.graph;
  DbPool db_a(f.params, 3), db_b(f.params, 3);
  obs::Registry ma, mb;
  RouteService a(db_a, cfg_with_tailer(true), ma), b(db_b, cfg_with_tailer(true), mb);
  a.init();
  b.init();

  // B computes and caches every route.
  for (std::uint32_t s = 0; s < g.n; ++s)
    for (std::uint32_t t = 0; t < g.n; ++t) ASSERT_EQ(b.route(s, t).route->cost_ms, oracle::shortest_cost(g, s, t));
  ASSERT_TRUE(b.route(0, g.n - 1).route_cache_hit);

  // A slows every edge down to 7 km/h (one batch, one epoch). B never hears from A directly.
  std::vector<EdgeUpdate> ups;
  std::vector<std::pair<std::uint32_t, std::uint32_t>> es;
  for (std::uint32_t e = 0; e < g.m; ++e) {
    ups.push_back(EdgeUpdate{e, 7u, std::nullopt});
    es.emplace_back(e, 7u);
  }
  const auto r = a.apply_updates(ups);
  ASSERT_GT(r.epoch, 0u);
  ASSERT_TRUE(b.wait_applied(r.epoch, 3s)) << "B's tailer did not apply A's update";
  const auto h = with_speeds(g, es);
  for (std::uint32_t s = 0; s < g.n; ++s)
    for (std::uint32_t t = 0; t < g.n; ++t) {
      const auto o = b.route(s, t);
      EXPECT_EQ(o.route->cost_ms, oracle::shortest_cost(h, s, t)) << s << "->" << t;
      EXPECT_GE(o.epoch, r.epoch);
    }
  EXPECT_GE(b.adj_stats().invalidations, 1u);
}

TEST(Changelog, ABatchIsOneTransactionAndOneEpoch) {
  REQUIRE_DB();
  auto f = load_fixture();
  const auto& g = f.res.graph;
  ASSERT_GE(g.m, 3u);
  DbPool db(f.params, 2);
  obs::Registry m;
  RouteService svc(db, cfg_with_tailer(false), m);
  svc.init();
  const auto before = svc.applied_epoch();
  const auto r = svc.apply_updates({EdgeUpdate{0, 11u, std::nullopt}, EdgeUpdate{1, 12u, std::nullopt},
                                    EdgeUpdate{999999, 13u, std::nullopt}, EdgeUpdate{2, 13u, std::nullopt}},
                                   /*wait_applied=*/true);
  EXPECT_EQ(r.epoch, before + 1);
  EXPECT_TRUE(r.results[0].found && r.results[1].found && r.results[3].found);
  EXPECT_FALSE(r.results[2].found);
  EXPECT_EQ(svc.applied_epoch(), r.epoch);
  mysql::Connection c(f.params);
  EXPECT_EQ(scalar(c, "SELECT COUNT(*) FROM graph_changelog WHERE seq = " + std::to_string(r.epoch)), 3u);
  const auto h = with_speeds(g, {{0, 11u}, {1, 12u}, {2, 13u}});
  for (std::uint32_t s = 0; s < g.n; ++s)
    for (std::uint32_t t = 0; t < g.n; ++t) EXPECT_EQ(svc.route(s, t).route->cost_ms, oracle::shortest_cost(h, s, t));
}

TEST(Changelog, UnknownEdgeLeavesTheEpochAndChangelogUnchanged) {
  REQUIRE_DB();
  auto f = load_fixture();
  DbPool db(f.params, 2);
  obs::Registry m;
  RouteService svc(db, cfg_with_tailer(false), m);
  svc.init();
  const auto e0 = svc.applied_epoch();
  const auto r = svc.update_edge(EdgeUpdate{999999, 10u, std::nullopt}, true);
  EXPECT_FALSE(r.found);
  mysql::Connection c(f.params);
  EXPECT_EQ(graph_store::committed_epoch(c), e0);
  EXPECT_EQ(scalar(c, "SELECT COUNT(*) FROM graph_changelog"), 0u);
}

TEST(Changelog, MinEpochWaitTimesOutForAnEpochThatNeverCommits) {
  REQUIRE_DB();
  auto f = load_fixture();
  DbPool db(f.params, 2);
  obs::Registry m;
  RouteService svc(db, cfg_with_tailer(true), m);
  svc.init();
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_FALSE(svc.wait_applied(svc.applied_epoch() + 5, 150ms));
  EXPECT_GE(std::chrono::steady_clock::now() - t0, 140ms);
  EXPECT_TRUE(svc.wait_applied(svc.applied_epoch(), 0ms));  // already applied: immediate
}

TEST(Changelog, ARestartedServiceCatchesUpFromTheCommittedEpoch) {
  REQUIRE_DB();
  auto f = load_fixture();
  const auto& g = f.res.graph;
  std::uint64_t epoch = 0;
  {
    DbPool db(f.params, 2);
    obs::Registry m;
    RouteService svc(db, cfg_with_tailer(true), m);
    svc.init();
    for (std::uint32_t e = 0; e < 3; ++e) epoch = svc.update_edge(EdgeUpdate{e, 9u, std::nullopt}).epoch;
  }  // "process" stops
  DbPool db(f.params, 2);
  obs::Registry m;
  RouteService svc(db, cfg_with_tailer(true), m);
  svc.init();
  EXPECT_EQ(svc.applied_epoch(), epoch);
  EXPECT_EQ(svc.route_cache().epoch(), epoch);
  const auto h = with_speeds(g, {{0, 9u}, {1, 9u}, {2, 9u}});
  for (std::uint32_t s = 0; s < g.n; ++s)
    for (std::uint32_t t = 0; t < g.n; ++t) EXPECT_EQ(svc.route(s, t).route->cost_ms, oracle::shortest_cost(h, s, t));
}
