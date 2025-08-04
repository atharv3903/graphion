#include "ingest/scc.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <utility>
#include <vector>

using graphion::ingest::tarjan_scc;

namespace {
struct Csr {
  std::uint32_t n;
  std::vector<std::uint32_t> first, dst;
};
Csr make(std::uint32_t n, std::vector<std::pair<std::uint32_t, std::uint32_t>> edges) {
  std::sort(edges.begin(), edges.end());
  Csr g{n, std::vector<std::uint32_t>(n + 1, 0), {}};
  for (auto [u, v] : edges) {
    ++g.first[u + 1];
    g.dst.push_back(v);
  }
  for (std::uint32_t i = 0; i < n; ++i) g.first[i + 1] += g.first[i];
  return g;
}
}  // namespace

TEST(Scc, CycleWithTailAndIsolatedNode) {
  // 0->1->2->0 is a cycle; 2->3 is a tail; 4 is isolated.
  auto g = make(5, {{0, 1}, {1, 2}, {2, 0}, {2, 3}});
  auto r = tarjan_scc(g.n, g.first, g.dst);
  EXPECT_EQ(r.count, 3u);
  EXPECT_EQ(r.sizes[r.largest], 3u);
  EXPECT_EQ(r.component[0], r.component[1]);
  EXPECT_EQ(r.component[1], r.component[2]);
  EXPECT_NE(r.component[3], r.component[0]);
  EXPECT_NE(r.component[4], r.component[0]);
}

TEST(Scc, TwoCyclesJoinedOneWayStaySeparate) {
  // {0,1} and {2,3} are cycles; 1->2 connects them in one direction only.
  auto g = make(4, {{0, 1}, {1, 0}, {2, 3}, {3, 2}, {1, 2}});
  auto r = tarjan_scc(g.n, g.first, g.dst);
  EXPECT_EQ(r.count, 2u);
  EXPECT_NE(r.component[0], r.component[2]);
}

TEST(Scc, LongChainDoesNotOverflowTheStack) {
  // A 1,000,000-node directed cycle: a recursive Tarjan would recurse 1e6 deep.
  constexpr std::uint32_t n = 1'000'000;
  std::vector<std::pair<std::uint32_t, std::uint32_t>> e;
  e.reserve(n);
  for (std::uint32_t i = 0; i < n; ++i) e.emplace_back(i, (i + 1) % n);
  auto g = make(n, std::move(e));
  auto r = tarjan_scc(g.n, g.first, g.dst);
  EXPECT_EQ(r.count, 1u);
  EXPECT_EQ(r.sizes[0], n);
}
