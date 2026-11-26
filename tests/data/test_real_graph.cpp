// Whole-graph checks on the real IIT Bombay extract (data/iitb.osm). Skipped if the file is absent.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <random>
#include <unordered_map>

#include "graph/oracle.h"
#include "ingest/build_graph.h"

using namespace graphion;
using namespace graphion::ingest;

namespace {
const std::string kOsm = std::string(GRAPHION_DATA_DIR) + "/iitb.osm";

const IngestResult& real() {
  static const IngestResult r = ingest_osm_file(kOsm);
  return r;
}
}  // namespace

#define REQUIRE_DATA()                                                                 \
  do {                                                                                 \
    if (!std::filesystem::exists(kOsm)) GTEST_SKIP() << kOsm << " missing (scripts/fetch_osm.sh)"; \
  } while (0)

TEST(RealGraph, IsLargeAndValid) {
  REQUIRE_DATA();
  const auto& g = real().graph;
  EXPECT_GT(g.n, 5000u);
  EXPECT_GT(g.m, g.n);  // roads: more directed edges than nodes
  EXPECT_NO_THROW(g.validate());
}

TEST(RealGraph, EveryNodeReachesEveryNode) {
  REQUIRE_DATA();
  const auto& g = real().graph;
  auto f = oracle::reachable(g, 0, false), b = oracle::reachable(g, 0, true);
  EXPECT_EQ(std::count(f.begin(), f.end(), true), static_cast<long>(g.n));
  EXPECT_EQ(std::count(b.begin(), b.end(), true), static_cast<long>(g.n));
}

TEST(RealGraph, DeterministicChecksum) {
  REQUIRE_DATA();
  EXPECT_EQ(ingest_osm_file(kOsm).graph.checksum(), real().graph.checksum());
}

TEST(RealGraph, HilbertOrderHasBetterLocalityThanOsmOrRandom) {
  REQUIRE_DATA();
  const auto& s = real().stats;
  EXPECT_GT(s.hilbert.same_block_frac, s.osm_id_order.same_block_frac);
  EXPECT_GT(s.hilbert.same_block_frac, s.random_order.same_block_frac);
  EXPECT_LT(s.hilbert.mean_abs_id_gap, s.random_order.mean_abs_id_gap);
}

// Contraction must not change any shortest path between nodes that survive it.
// Compare with the uncontracted graph (every OSM node kept) on random pairs.
TEST(RealGraph, ContractionPreservesShortestPaths) {
  REQUIRE_DATA();
  const auto& gc = real().graph;
  IngestOptions full;
  full.contract = false;
  const auto gf = ingest_osm_file(kOsm, full).graph;
  ASSERT_GT(gf.n, gc.n);
  std::unordered_map<std::int64_t, std::uint32_t> in_full;
  for (std::uint32_t v = 0; v < gf.n; ++v) in_full[gf.osm_id[v]] = v;

  std::mt19937 rng(5);
  std::uniform_int_distribution<std::uint32_t> pick(0, gc.n - 1);
  int compared = 0, max_diff = 0;
  double max_rel = 0, sum_rel = 0;
  for (int i = 0; i < 40; ++i) {
    const std::uint32_t s = pick(rng);
    const auto dc = oracle::sssp(gc, s);
    const auto df = oracle::sssp(gf, in_full.at(gc.osm_id[s]));
    for (int j = 0; j < 50; ++j) {
      const std::uint32_t t = pick(rng);
      const double a = static_cast<double>(dc[t]);
      const double b = static_cast<double>(df[in_full.at(gc.osm_id[t])]);
      // Per-edge rounding of metres and milliseconds accumulates along a path: allow 0.5% + 20 ms.
      ASSERT_NEAR(a, b, 20.0 + 0.005 * b) << "pair " << s << " -> " << t;
      max_diff = std::max(max_diff, static_cast<int>(std::abs(a - b)));
      if (b > 0) {
        max_rel = std::max(max_rel, std::abs(a - b) / b);
        sum_rel += std::abs(a - b) / b;
      }
      ++compared;
    }
  }
  RecordProperty("pairs_compared", compared);
  RecordProperty("max_abs_diff_ms", max_diff);
  RecordProperty("max_rel_diff_ppm", static_cast<int>(max_rel * 1e6));
  RecordProperty("mean_rel_diff_ppm", static_cast<int>(sum_rel / compared * 1e6));
}
