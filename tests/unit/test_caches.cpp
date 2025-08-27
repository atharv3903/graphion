#include <gtest/gtest.h>

#include <thread>
#include <vector>

#include "cache/adj_cache.h"
#include "cache/route_cache.h"

using namespace graphion;

namespace {
AdjCache::Value list_of(std::uint32_t dst) {
  return std::make_shared<const AdjList>(AdjList{AdjEdge{dst, 10, 10, 0}});
}
RouteCache::Value route_at(std::uint64_t epoch, std::uint32_t cost = 1) {
  auto r = std::make_shared<RouteResult>();
  r->found = true;
  r->cost_ms = cost;
  r->epoch = epoch;
  return r;
}
}  // namespace

// ---------------------------------------------------------------- AdjCache

TEST(AdjCache, DefaultCapacityIs2048) {  // the resume's number is the default, not a comment
  AdjCache c;
  EXPECT_EQ(c.capacity(), 2048u);
}

TEST(AdjCache, HitMissAndLruEviction) {
  AdjCache c(2);
  EXPECT_EQ(c.get(1), nullptr);
  c.insert(1, list_of(10), c.fill_ticket());
  c.insert(2, list_of(20), c.fill_ticket());
  ASSERT_NE(c.get(1), nullptr);            // 1 becomes most recently used
  c.insert(3, list_of(30), c.fill_ticket());  // evicts 2, the least recently used
  EXPECT_NE(c.get(1), nullptr);
  EXPECT_EQ(c.get(2), nullptr);
  EXPECT_NE(c.get(3), nullptr);
  const auto s = c.stats();
  EXPECT_EQ(s.size, 2u);
  EXPECT_EQ(s.evictions, 1u);
  EXPECT_EQ(s.hits, 3u);
  EXPECT_EQ(s.misses, 2u);
}

TEST(AdjCache, ReaderKeepsValueAfterEviction) {
  AdjCache c(1);
  c.insert(1, list_of(10), c.fill_ticket());
  auto held = c.get(1);
  c.insert(2, list_of(20), c.fill_ticket());  // evicts 1
  ASSERT_NE(held, nullptr);
  EXPECT_EQ((*held)[0].dst, 10u);  // still valid: shared ownership
}

TEST(AdjCache, InvalidateRemovesEntry) {
  AdjCache c(8);
  c.insert(5, list_of(1), c.fill_ticket());
  c.invalidate(5);
  EXPECT_EQ(c.get(5), nullptr);
  EXPECT_EQ(c.stats().invalidations, 1u);
}

TEST(AdjCache, FillOlderThanInvalidationIsRejected) {
  AdjCache c(8);
  const auto ticket = c.fill_ticket();  // reader takes its ticket, then reads the DB...
  c.invalidate(7);                      // ...meanwhile an update commits and invalidates node 7
  EXPECT_FALSE(c.insert(7, list_of(1), ticket));
  EXPECT_EQ(c.get(7), nullptr);
  EXPECT_EQ(c.stats().stale_rejects, 1u);
  // A fresh read (new ticket) is accepted.
  EXPECT_TRUE(c.insert(7, list_of(2), c.fill_ticket()));
}

TEST(AdjCache, InvalidationOfOtherNodesDoesNotRejectUnrelatedFills) {
  AdjCache c(8);
  const auto ticket = c.fill_ticket();
  c.invalidate(1);  // different slot (1 vs 2 mod 1024)
  EXPECT_TRUE(c.insert(2, list_of(1), ticket));
}

TEST(AdjCache, ConcurrentUseKeepsInvariants) {
  AdjCache c(64);
  std::vector<std::thread> ts;
  for (int t = 0; t < 8; ++t)
    ts.emplace_back([&, t] {
      for (std::uint32_t i = 0; i < 20000; ++i) {
        const std::uint32_t node = (i * 7 + static_cast<std::uint32_t>(t)) % 200;
        if (!c.get(node)) c.insert(node, list_of(node), c.fill_ticket());
        if (i % 97 == 0) c.invalidate(node);
      }
    });
  for (auto& t : ts) t.join();
  const auto s = c.stats();
  EXPECT_LE(s.size, 64u);
  EXPECT_EQ(s.hits + s.misses, 8u * 20000u);
}

// ---------------------------------------------------------------- RouteCache

TEST(RouteCache, HitThenEpochBumpMakesEntryStaleAndRemovesIt) {
  RouteCache c(8);
  c.put(1, 2, route_at(c.epoch(), 42));
  auto v = c.get(1, 2);
  ASSERT_NE(v, nullptr);
  EXPECT_EQ(v->cost_ms, 42u);
  c.bump_epoch();
  EXPECT_EQ(c.get(1, 2), nullptr);
  const auto s = c.stats();
  EXPECT_EQ(s.stale, 1u);
  EXPECT_EQ(s.size, 0u);  // deleted on lookup: no unbounded growth like v1
}

TEST(RouteCache, RouteComputedDuringAnUpdateIsNotCached) {
  RouteCache c(8);
  const auto e = c.epoch();  // search starts
  c.bump_epoch();            // an update lands while it runs
  c.put(1, 2, route_at(e));
  EXPECT_EQ(c.get(1, 2), nullptr);
  EXPECT_EQ(c.stats().dropped_stale_puts, 1u);
}

TEST(RouteCache, CapacityIsBoundedAndClockKeepsReferencedEntries) {
  RouteCache c(3);
  c.put(1, 1, route_at(0));
  c.put(2, 2, route_at(0));
  c.put(3, 3, route_at(0));
  ASSERT_NE(c.get(1, 1), nullptr);  // referenced: gets a second chance
  c.put(4, 4, route_at(0));         // must evict an unreferenced entry (2,2)
  EXPECT_NE(c.get(1, 1), nullptr);
  EXPECT_EQ(c.get(2, 2), nullptr);
  EXPECT_NE(c.get(4, 4), nullptr);
  EXPECT_EQ(c.stats().size, 3u);
  for (std::uint32_t i = 10; i < 1000; ++i) c.put(i, i, route_at(0));
  EXPECT_EQ(c.stats().size, 3u);
}
