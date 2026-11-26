// Stage 6 (#4): ShardedLru — LRU behaviour against reference models, sampled promotion invariants,
// miss coalescing (deterministic), coalescing x invalidation correctness, the stale-fill race, a
// concurrent stress test (run under TSan), and Dijkstra over a sharded block cache from 8 threads.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <list>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

#include "cache/block.h"
#include "cache/sharded_lru.h"
#include "graph/csr_graph.h"
#include "graph/oracle.h"
#include "search/adjacency.h"
#include "search/dijkstra.h"
#include "service/route_service.h"

using namespace graphion;
using namespace std::chrono_literals;

namespace {

using IntCache = ShardedLru<int>;
std::shared_ptr<const int> val(int v) { return std::make_shared<const int>(v); }

ShardedCacheOptions opts(std::size_t cap, std::size_t shards, bool sampled, bool coalesce = true) {
  ShardedCacheOptions o;
  o.capacity = cap;
  o.shards = shards;
  o.sampled_promotion = sampled;
  o.coalesce_misses = coalesce;
  return o;
}

// Waits until pred() holds or 5 s pass.
template <class P>
bool eventually(P pred) {
  const auto end = std::chrono::steady_clock::now() + 5s;
  while (!pred()) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

// Reference model: one exact LRU list per shard (key % shards), each with capacity cap/shards.
struct LruModel {
  std::vector<std::list<std::uint32_t>> lists;
  std::size_t per;
  LruModel(std::size_t cap, std::size_t shards) : lists(shards), per((cap + shards - 1) / shards) {}
  std::list<std::uint32_t>& of(std::uint32_t k) { return lists[k % lists.size()]; }
  bool has(std::uint32_t k) { return std::find(of(k).begin(), of(k).end(), k) != of(k).end(); }
  void touch(std::uint32_t k) {
    auto& l = of(k);
    l.remove(k);
    l.push_front(k);
    if (l.size() > per) l.pop_back();
  }
  void erase(std::uint32_t k) { of(k).remove(k); }
  std::size_t size() const {
    std::size_t s = 0;
    for (auto& l : lists) s += l.size();
    return s;
  }
};

void run_model(std::size_t cap, std::size_t shards, std::uint64_t seed) {
  IntCache c(opts(cap, shards, /*sampled=*/false));
  LruModel m(cap, shards);
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<int> op(0, 9);
  std::uniform_int_distribution<std::uint32_t> key(0, 63);
  for (int i = 0; i < 20000; ++i) {
    const auto k = key(rng);
    const int o = op(rng);
    if (o < 5) {
      const auto v = c.get(k);
      ASSERT_EQ(v != nullptr, m.has(k)) << "step " << i;
      if (v) {
        ASSERT_EQ(*v, static_cast<int>(k));
        m.touch(k);
      }
    } else if (o < 9) {
      ASSERT_TRUE(c.insert(k, val(static_cast<int>(k)), c.fill_ticket()));
      m.touch(k);
    } else {
      c.invalidate(k);
      m.erase(k);
    }
    ASSERT_EQ(c.stats().size, m.size());
    ASSERT_LE(c.stats().size, c.capacity());
  }
}

}  // namespace

// ---------------------------------------------------------------- structure and LRU

TEST(ShardedLru, DefaultsAre16ShardsOf128EntriesSampledAndCoalescing) {
  IntCache c;
  EXPECT_EQ(c.capacity(), 2048u);
  EXPECT_EQ(c.shard_count(), 16u);
  EXPECT_TRUE(c.options().sampled_promotion);
  EXPECT_TRUE(c.options().coalesce_misses);
  const RouteServiceConfig cfg;
  EXPECT_EQ(cfg.impl, AdjCacheImpl::Qsbr);  // stage 7 default (stage 6: Sharded)
  EXPECT_EQ(cfg.shards, 16u);
}

TEST(ShardedLru, OneShardExactPromotionMatchesAGlobalLruModel) { run_model(16, 1, 1); }

TEST(ShardedLru, SixteenShardsExactPromotionMatchesAPerShardLruModel) { run_model(32, 16, 2); }

TEST(ShardedLru, SampledPromotionKeepsCapacityAndValuesCorrect) {
  IntCache c(opts(24, 4, /*sampled=*/true));
  std::mt19937_64 rng(3);
  std::uniform_int_distribution<int> op(0, 9);
  std::uniform_int_distribution<std::uint32_t> key(0, 99);
  for (int i = 0; i < 20000; ++i) {
    const auto k = key(rng);
    const int o = op(rng);
    if (o < 6) {
      if (auto v = c.get(k)) {
        ASSERT_EQ(*v, static_cast<int>(k));
      }
    } else if (o < 9) {
      ASSERT_TRUE(c.insert(k, val(static_cast<int>(k)), c.fill_ticket()));
      ASSERT_NE(c.get(k), nullptr);  // just inserted at its shard's head
    } else {
      c.invalidate(k);
      ASSERT_EQ(c.get(k), nullptr);
    }
    ASSERT_LE(c.stats().size, c.capacity());
  }
}

// ---------------------------------------------------------------- miss coalescing

TEST(ShardedLru, ConcurrentMissesOnOneKeyShareOneLoad) {
  IntCache c(opts(64, 4, true, /*coalesce=*/true));
  std::atomic<int> loads{0};
  constexpr int kThreads = 8;
  std::vector<std::thread> ts;
  std::vector<IntCache::Fill> got(kThreads);
  for (int t = 0; t < kThreads; ++t)
    ts.emplace_back([&, t] {
      got[static_cast<std::size_t>(t)] = c.fill(
          5,
          [&] {
            ++loads;
            // Hold the load until every other thread has joined it (deterministic, no sleeps-as-sync).
            EXPECT_TRUE(eventually([&] { return c.stats().coalesced == kThreads - 1; }));
            return val(55);
          },
          {});
    });
  for (auto& t : ts) t.join();
  EXPECT_EQ(loads.load(), 1);
  int loaded = 0, waited = 0;
  for (const auto& f : got) {
    ASSERT_NE(f.value, nullptr);
    EXPECT_EQ(*f.value, 55);
    EXPECT_EQ(f.value, got[0].value);  // the same object
    loaded += f.loaded;
    waited += f.waited;
  }
  EXPECT_EQ(loaded, 1);
  EXPECT_EQ(waited, kThreads - 1);
  EXPECT_EQ(c.stats().loads, 1u);
  EXPECT_EQ(c.inflight_count(5), 0u);
  ASSERT_NE(c.get(5), nullptr);
}

TEST(ShardedLru, WithoutCoalescingEveryMissLoads) {
  IntCache c(opts(64, 4, true, /*coalesce=*/false));
  std::atomic<int> loads{0}, arrived{0};
  std::vector<std::thread> ts;
  for (int t = 0; t < 4; ++t)
    ts.emplace_back([&] {
      c.fill(
          5,
          [&] {
            ++loads;
            ++arrived;
            EXPECT_TRUE(eventually([&] { return arrived.load() == 4; }));  // all four inside their loads
            return val(55);
          },
          {});
    });
  for (auto& t : ts) t.join();
  EXPECT_EQ(loads.load(), 4);
}

TEST(ShardedLru, LoaderErrorReachesEveryWaiterAndNothingIsCached) {
  IntCache c(opts(64, 4, true, true));
  std::atomic<int> errors{0};
  std::vector<std::thread> ts;
  for (int t = 0; t < 4; ++t)
    ts.emplace_back([&] {
      try {
        c.fill(
            9,
            [&]() -> std::shared_ptr<const int> {
              EXPECT_TRUE(eventually([&] { return c.stats().coalesced == 3; }));
              throw std::runtime_error("db down");
            },
            {});
      } catch (const std::runtime_error&) {
        ++errors;
      }
    });
  for (auto& t : ts) t.join();
  EXPECT_EQ(errors.load(), 4);
  EXPECT_EQ(c.get(9), nullptr);
  EXPECT_EQ(c.inflight_count(9), 0u);
  EXPECT_EQ(*c.fill(9, [] { return val(1); }, {}).value, 1);  // the next miss loads normally
}

TEST(ShardedLru, InvalidationDetachesAnInFlightLoad) {
  // A load that started before an update must not be joined by requests arriving after the
  // invalidation: they would get pre-commit edges under the new route epoch.
  IntCache c(opts(64, 4, true, true));
  std::promise<void> release;
  auto release_f = release.get_future().share();
  auto old_load = std::async(std::launch::async, [&] {
    return c.fill(
        3,
        [&] {
          release_f.wait();
          return val(100);  // "read before the commit"
        },
        {});
  });
  ASSERT_TRUE(eventually([&] { return c.inflight_count(3) == 1; }));
  c.invalidate(3);  // the writer committed, then invalidates
  EXPECT_EQ(c.inflight_count(3), 0u);

  const auto fresh = c.fill(3, [] { return val(200); }, {});  // arrives after the invalidation
  EXPECT_TRUE(fresh.loaded);
  EXPECT_FALSE(fresh.waited);
  EXPECT_EQ(*fresh.value, 200);

  release.set_value();
  const auto old = old_load.get();
  EXPECT_EQ(*old.value, 100);  // its own caller (started before the update) uses what it read
  EXPECT_TRUE(old.rejected);   // but it is not cached
  ASSERT_NE(c.get(3), nullptr);
  EXPECT_EQ(*c.get(3), 200);
}

// ---------------------------------------------------------------- stale-fill race (#2) on ShardedLru

TEST(ShardedLru, StaleFillIsRejectedWithAndWithoutCoalescing) {
  for (bool coalesce : {true, false}) {
    IntCache c(opts(64, 4, true, coalesce));
    std::atomic<int> row{100};
    std::promise<void> loaded, go;
    auto go_f = go.get_future().share();
    std::thread reader([&] {
      const auto f = c.fill(
          7, [&] { return val(row.load()); },
          [&] {
            loaded.set_value();
            go_f.wait();
          });
      EXPECT_EQ(*f.value, 100);
      EXPECT_TRUE(f.rejected);
    });
    loaded.get_future().wait();
    row = 200;         // commit
    c.invalidate(7);   // then invalidate
    go.set_value();
    reader.join();
    EXPECT_EQ(c.get(7), nullptr) << "coalesce=" << coalesce;
    EXPECT_EQ(*c.fill(7, [&] { return val(row.load()); }, {}).value, 200);
  }
}

// ---------------------------------------------------------------- concurrency

TEST(ShardedLru, ConcurrentMixedOperationsKeepInvariants) {
  IntCache c(opts(32, 4, true, true));
  std::atomic<bool> bad{false};
  std::vector<std::thread> ts;
  for (int t = 0; t < 8; ++t)
    ts.emplace_back([&, t] {
      std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 100);
      std::uniform_int_distribution<int> op(0, 9);
      std::uniform_int_distribution<std::uint32_t> key(0, 63);
      for (int i = 0; i < 20000; ++i) {
        const auto k = key(rng);
        const int o = op(rng);
        if (o < 6) {
          if (auto v = c.get(k); v && *v != static_cast<int>(k)) bad = true;
        } else if (o < 9) {
          const auto f = c.fill(k, [&] { return val(static_cast<int>(k)); }, {});
          if (*f.value != static_cast<int>(k)) bad = true;
        } else {
          c.invalidate(k);
        }
      }
    });
  for (auto& t : ts) t.join();
  EXPECT_FALSE(bad.load());
  EXPECT_LE(c.stats().size, c.capacity());
}

namespace {

CsrGraph ring_graph(std::uint32_t n, std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::uint32_t> pick(0, n - 1), len(5, 900), spd(10, 80);
  CsrGraph g;
  g.n = n;
  g.first_out.push_back(0);
  for (std::uint32_t v = 0; v < n; ++v) {
    std::vector<std::uint32_t> out{(v + 1) % n};
    for (int k = 0; k < 2; ++k)
      if (auto d = pick(rng); d != v) out.push_back(d);
    for (auto d : out) {
      g.dst.push_back(d);
      g.length_m.push_back(len(rng));
      g.speed_kmph.push_back(static_cast<std::uint8_t>(spd(rng)));
    }
    g.first_out.push_back(static_cast<std::uint32_t>(g.dst.size()));
  }
  g.m = static_cast<std::uint32_t>(g.dst.size());
  return g;
}

}  // namespace

TEST(ShardedLru, EightThreadsRouteOverATinyShardedBlockCacheAndMatchTheOracle) {
  const auto g = ring_graph(2000, 31);
  const std::uint32_t shift = 5;  // 63 blocks
  ShardedLru<Block> cache(opts(8, 4, true, true));  // far smaller than a search's working set
  std::atomic<int> mismatches{0};
  std::vector<std::thread> ts;
  for (int t = 0; t < 8; ++t)
    ts.emplace_back([&, t] {
      std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 7);
      std::uniform_int_distribution<std::uint32_t> pick(0, g.n - 1);
      for (int i = 0; i < 40; ++i) {
        const auto s = pick(rng), d = pick(rng);
        BlockAdjacency adj(cache, [&](std::uint32_t b) { return Block::from_csr(g, b, shift); }, shift);
        const auto r = dijkstra(g.n, s, d, adj);
        if (!r.found || r.cost_ms != oracle::shortest_cost(g, s, d)) ++mismatches;
      }
    });
  for (auto& t : ts) t.join();
  EXPECT_EQ(mismatches.load(), 0);
}
