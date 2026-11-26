#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <map>
#include <set>

#include "graph/csr_graph.h"
#include "graph/geo.h"
#include "graph/oracle.h"
#include "ingest/build_graph.h"
#include "ingest/osm_rules.h"

using namespace graphion;
using namespace graphion::ingest;

namespace {
const std::string kFixture = std::string(GRAPHION_SOURCE_DIR) + "/tests/fixtures/tiny.osm";

std::map<std::int64_t, std::uint32_t> id_by_osm(const CsrGraph& g) {
  std::map<std::int64_t, std::uint32_t> m;
  for (std::uint32_t v = 0; v < g.n; ++v) m[g.osm_id[v]] = v;
  return m;
}

// Edge u->v (by OSM id), or UINT32_MAX if absent.
std::uint32_t find_edge(const CsrGraph& g, std::int64_t from, std::int64_t to) {
  auto ids = id_by_osm(g);
  if (!ids.count(from) || !ids.count(to)) return UINT32_MAX;
  const auto u = ids[from], v = ids[to];
  for (auto e = g.out_begin(u); e < g.out_end(u); ++e)
    if (g.dst[e] == v) return e;
  return UINT32_MAX;
}

double dist_m(double lat1, double lon1, double lat2, double lon2) { return geo::haversine_m(lat1, lon1, lat2, lon2); }
}  // namespace

TEST(IngestFixture, CountsMatchHandAnalysis) {
  auto r = ingest_osm_file(kFixture);
  const auto& s = r.stats;
  EXPECT_EQ(s.osm_ways, 10u);
  EXPECT_EQ(s.ways_kept, 8u);      // footway and private road rejected
  EXPECT_EQ(s.ways_rejected, 2u);
  EXPECT_EQ(s.ways_oneway, 3u);    // 102 (oneway=yes), 105 (oneway=yes), 108 (roundabout)
  EXPECT_EQ(s.ways_with_maxspeed, 1u);
  EXPECT_EQ(s.graph_nodes, 7u);    // 1,3,4,6,7,10,11 ; 2,5,12 contracted
  EXPECT_EQ(s.edges_raw, 14u);
  EXPECT_EQ(s.scc_count, 2u);      // {1,3,4,6,10,11} and {7}
  EXPECT_EQ(s.nodes_dropped_scc, 1u);
  EXPECT_EQ(s.edges_dropped_scc, 1u);
  EXPECT_EQ(r.graph.n, 6u);
  EXPECT_EQ(r.graph.m, 13u);
}

TEST(IngestFixture, ContractedAndFilteredNodesAreGone) {
  auto g = ingest_osm_file(kFixture).graph;
  std::set<std::int64_t> osm(g.osm_id.begin(), g.osm_id.end());
  EXPECT_EQ(osm, (std::set<std::int64_t>{1, 3, 4, 6, 10, 11}));
}

TEST(IngestFixture, ContractedEdgeLengthIsSumOfSegments) {
  auto g = ingest_osm_file(kFixture).graph;
  const auto e = find_edge(g, 1, 3);
  ASSERT_NE(e, UINT32_MAX);
  const double expect = dist_m(19.1300, 72.9100, 19.1310, 72.9100) + dist_m(19.1310, 72.9100, 19.1320, 72.9100);
  EXPECT_NEAR(g.length_m[e], expect, 1.0);  // integer metres
}

TEST(IngestFixture, OnewayRespected) {
  auto g = ingest_osm_file(kFixture).graph;
  EXPECT_NE(find_edge(g, 4, 6), UINT32_MAX);  // along the oneway (through contracted node 5)
  EXPECT_EQ(find_edge(g, 6, 4), UINT32_MAX);  // never against it
  EXPECT_EQ(g.speed_kmph[find_edge(g, 4, 6)], default_speed_kmph("primary"));
}

TEST(IngestFixture, MaxspeedApplied) {
  auto g = ingest_osm_file(kFixture).graph;
  const auto e = find_edge(g, 3, 4);
  ASSERT_NE(e, UINT32_MAX);
  EXPECT_EQ(g.speed_kmph[e], 20);
}

TEST(IngestFixture, RoundaboutIsOnewayAroundTheRing) {
  auto g = ingest_osm_file(kFixture).graph;
  const auto fwd = find_edge(g, 10, 11);   // 10 -> 11 directly
  const auto back = find_edge(g, 11, 10);  // 11 -> 12 -> 10 (the only way back around the ring)
  ASSERT_NE(fwd, UINT32_MAX);
  ASSERT_NE(back, UINT32_MAX);
  const double direct = dist_m(19.1320, 72.9120, 19.1325, 72.9125);
  const double around = dist_m(19.1325, 72.9125, 19.1315, 72.9125) + dist_m(19.1315, 72.9125, 19.1320, 72.9120);
  EXPECT_NEAR(g.length_m[fwd], direct, 1.0);
  EXPECT_NEAR(g.length_m[back], around, 1.0);
}

TEST(IngestFixture, ResultIsStronglyConnected) {
  auto g = ingest_osm_file(kFixture).graph;
  auto f = oracle::reachable(g, 0, false), b = oracle::reachable(g, 0, true);
  EXPECT_TRUE(std::all_of(f.begin(), f.end(), [](bool x) { return x; }));
  EXPECT_TRUE(std::all_of(b.begin(), b.end(), [](bool x) { return x; }));
}

TEST(IngestFixture, DeterministicOutput) {
  auto a = ingest_osm_file(kFixture).graph;
  auto b = ingest_osm_file(kFixture).graph;
  EXPECT_EQ(a.checksum(), b.checksum());
}

TEST(IngestFixture, ContractionPreservesShortestPaths) {
  IngestOptions full;
  full.contract = false;
  auto gc = ingest_osm_file(kFixture).graph;
  auto gf = ingest_osm_file(kFixture, full).graph;
  EXPECT_EQ(gf.n, 9u);  // contracted graph's 6 nodes + 2, 5, 12
  auto ic = id_by_osm(gc), ifull = id_by_osm(gf);
  // Rounding bound. Lengths are stored in whole metres per edge, so a contracted edge (rounded once)
  // and the chain it replaces (each piece rounded) can differ by up to 0.5 m per piece. A path has
  // at most n_full edges; at the slowest speed in the network (15 km/h) 0.5 m costs 120 ms, plus up
  // to 1 ms of millisecond rounding per edge. Example caught by this test: 11->12->10 is
  // 111.19 + 76.49 = 187.69 m -> 188 m contracted, but 111 + 76 = 187 m uncontracted: 1 m = 103 ms at 35 km/h.
  const double per_edge_ms = 0.5 * 3600.0 / 15.0 + 1.0;
  const double tolerance = per_edge_ms * (gf.n + 1);
  double worst = 0;
  for (auto [a, ua] : ic) {
    for (auto [b, ub] : ic) {
      const auto dc = oracle::shortest_cost(gc, ua, ub);
      const auto df = oracle::shortest_cost(gf, ifull[a], ifull[b]);
      ASSERT_NE(dc, oracle::kUnreachable);
      ASSERT_NE(df, oracle::kUnreachable);
      EXPECT_NEAR(static_cast<double>(dc), static_cast<double>(df), tolerance) << a << " -> " << b;
      worst = std::max(worst, std::abs(static_cast<double>(dc) - static_cast<double>(df)));
    }
  }
  RecordProperty("worst_abs_diff_ms", static_cast<int>(worst));
}

TEST(IngestFixture, GraphBinRoundTrip) {
  auto g = ingest_osm_file(kFixture).graph;
  const auto path = (std::filesystem::temp_directory_path() / "graphion_fixture_graph.bin").string();
  save_graph(g, path);
  auto h = load_graph(path);
  EXPECT_EQ(h.n, g.n);
  EXPECT_EQ(h.m, g.m);
  EXPECT_EQ(h.checksum(), g.checksum());
  std::filesystem::remove(path);
}
