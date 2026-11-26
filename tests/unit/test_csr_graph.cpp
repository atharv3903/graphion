#include "graph/csr_graph.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#include "graph/oracle.h"

using namespace graphion;

namespace {
// 0 -> 1 -> 2 -> 0 triangle plus a shortcut 0 -> 2.
CsrGraph triangle() {
  CsrGraph g;
  g.n = 3;
  g.m = 4;
  g.lat_e7 = {191300000, 191310000, 191320000};
  g.lon_e7 = {729100000, 729100000, 729100000};
  g.osm_id = {10, 20, 30};
  g.first_out = {0, 2, 3, 4};
  g.dst = {1, 2, 2, 0};
  g.length_m = {100, 500, 100, 100};
  g.speed_kmph = {36, 36, 36, 36};  // 36 km/h = 10 m/s -> 100 m = 10,000 ms
  return g;
}
}  // namespace

TEST(CsrGraph, TravelTime) {
  EXPECT_EQ(travel_time_ms(100, 36), 10000u);  // 100 m at 10 m/s
  EXPECT_EQ(travel_time_ms(1, 255), 14u);
  EXPECT_EQ(travel_time_ms(0, 50), 1u);        // never zero: zero-cost edges break shortest-path tie handling
  EXPECT_EQ(travel_time_ms(10, 0), UINT32_MAX);
}

TEST(CsrGraph, ValidateCatchesBrokenGraphs) {
  auto g = triangle();
  EXPECT_NO_THROW(g.validate());
  auto bad = g;
  bad.dst[0] = 7;
  EXPECT_THROW(bad.validate(), std::runtime_error);
  bad = g;
  bad.dst[0] = 0;  // self loop
  EXPECT_THROW(bad.validate(), std::runtime_error);
  bad = g;
  bad.first_out = {0, 3, 2, 4};  // not monotone
  EXPECT_THROW(bad.validate(), std::runtime_error);
}

TEST(CsrGraph, SaveLoadRoundTripAndCorruptionDetected) {
  auto g = triangle();
  const auto path = (std::filesystem::temp_directory_path() / "graphion_triangle.bin").string();
  save_graph(g, path);
  auto h = load_graph(path);
  EXPECT_EQ(h.dst, g.dst);
  EXPECT_EQ(h.checksum(), g.checksum());
  {  // flip one payload byte
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(60);
    char c = 0x5A;
    f.write(&c, 1);
  }
  EXPECT_THROW(load_graph(path), std::runtime_error);
  std::filesystem::remove(path);
}

TEST(Oracle, ShortestPathsOnTriangle) {
  auto g = triangle();
  EXPECT_EQ(oracle::shortest_cost(g, 0, 2), 20000u);  // 0->1->2 (200 m) beats 0->2 (500 m)
  EXPECT_EQ(oracle::shortest_cost(g, 2, 1), 20000u);  // 2->0->1
  auto d = oracle::sssp(g, 0);
  EXPECT_EQ(d[0], 0u);
  EXPECT_EQ(d[1], 10000u);
}
