// Stage 7 (#5): QSBR reclamation and the lock-free-read cache. Built to be checked by ASan (any
// use-after-free or leak) and TSan (any data race) in the asan/tsan presets: values carry a canary
// that their destructor overwrites, and created/freed counts must balance.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

#include "cache/block.h"
#include "cache/qsbr.h"
#include "cache/qsbr_cache.h"
#include "cache/qsbr_traits.h"
#include "graph/csr_graph.h"
#include "graph/oracle.h"
#include "search/adjacency.h"
#include "search/dijkstra.h"

using namespace graphion;
using namespace std::chrono_literals;

namespace {

constexpr std::uint32_t kAlive = 0xC0FFEE;
std::atomic<long> g_created{0}, g_freed{0};

struct TestVal {
  explicit TestVal(std::uint32_t k) : key(k) { ++g_created; }
  ~TestVal() {
    canary = 0xDEAD;
    ++g_freed;
  }
  std::uint32_t key;
  std::uint32_t canary = kAlive;
};

struct CountGuard {  // every test must free exactly what it created
  CountGuard() {
    g_created = 0;
    g_freed = 0;
  }
  ~CountGuard() { EXPECT_EQ(g_created.load(), g_freed.load()) << "leak or double free"; }
};

template <class P>
bool eventually(P pred) {
  const auto end = std::chrono::steady_clock::now() + 5s;
  while (!pred()) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

}  // namespace

template <>
struct graphion::QsbrTraits<TestVal> {
  static void destroy(const TestVal* p) noexcept { delete p; }
  static std::size_t bytes(const TestVal*) noexcept { return sizeof(TestVal); }
};

namespace {

using Cache = QsbrCache<TestVal>;
QsbrCacheOptions opts(std::size_t keys, std::size_t cap, bool coalesce = true) {
  QsbrCacheOptions o;
  o.keys = keys;
  o.capacity = cap;
  o.coalesce_misses = coalesce;
  return o;
}
void del_test(const void* p) { delete static_cast<const TestVal*>(p); }

}  // namespace

// ---------------------------------------------------------------- QsbrDomain

TEST(QsbrDomain, RetiredObjectWaitsForEveryThreadOnlineAtRetirement) {
  CountGuard cg;
  QsbrDomain d;
  std::promise<void> online, done;
  auto done_f = done.get_future().share();
  std::thread reader([&] {
    d.online();
    online.set_value();
    done_f.wait();
    d.offline();
  });
  online.get_future().wait();
  d.retire(new TestVal(1), &del_test, sizeof(TestVal));
  EXPECT_EQ(d.reclaim(), 0u);  // the reader went online before the retirement: it may hold it
  EXPECT_EQ(g_freed.load(), 0);
  done.set_value();
  reader.join();  // its offline() reclaims
  EXPECT_EQ(g_freed.load(), 1);
  EXPECT_EQ(d.stats().retired_now, 0u);
}

TEST(QsbrDomain, OfflineAndLaterOnlineThreadsDoNotBlockReclamation) {
  CountGuard cg;
  QsbrDomain d;
  std::thread([&] {
    d.online();
    d.offline();
  }).join();  // registered, now offline
  d.retire(new TestVal(2), &del_test, sizeof(TestVal));
  std::promise<void> online, done;
  auto done_f = done.get_future().share();
  std::thread late([&] {
    d.online();  // after the retirement: cannot have seen the object
    online.set_value();
    done_f.wait();
    d.offline();
  });
  online.get_future().wait();
  EXPECT_EQ(d.reclaim(), 1u);
  done.set_value();
  late.join();
}

TEST(QsbrDomain, QuiescentPointFreesEarlierRetirementsWhileTheThreadStaysOnline) {
  CountGuard cg;
  QsbrDomain d;
  std::promise<void> online, step, done;
  auto step_f = step.get_future().share();
  auto done_f = done.get_future().share();
  std::promise<void> passed;
  std::thread reader([&] {
    d.online();
    online.set_value();
    step_f.wait();
    d.quiescent();  // "I hold nothing from before": still online, but with a fresh epoch
    passed.set_value();
    done_f.wait();
    d.offline();
  });
  online.get_future().wait();
  d.retire(new TestVal(5), &del_test, sizeof(TestVal));
  EXPECT_EQ(d.reclaim(), 0u);  // reader still on its old epoch
  step.set_value();
  passed.get_future().wait();  // the reader's quiescent() reclaims
  EXPECT_EQ(g_freed.load(), 1);
  EXPECT_TRUE(eventually([&] { return d.stats().retired_now == 0; }));
  done.set_value();
  reader.join();
}

TEST(QsbrDomain, DestructorFreesWhatIsStillRetired) {
  CountGuard cg;
  {
    QsbrDomain d;
    d.online();
    d.retire(new TestVal(3), &del_test, sizeof(TestVal));
    d.offline();  // reclaims already; retire one more without reclaiming:
    d.online();
    d.retire(new TestVal(4), &del_test, sizeof(TestVal));
    EXPECT_EQ(d.reclaim(), 0u);  // this thread is online with an older epoch
    d.offline();
  }
}

// ---------------------------------------------------------------- QsbrCache basics

TEST(QsbrCache, FillGetInvalidateAndCapacity) {
  CountGuard cg;
  QsbrDomain d;
  {
    Cache c(d, opts(16, 4));
    QsbrDomain::Guard g(d);
    for (std::uint32_t k = 0; k < 10; ++k) {
      const auto f = c.fill(k, [k] { return new TestVal(k); }, {});
      ASSERT_TRUE(f.loaded);
      ASSERT_EQ(f.value->key, k);
      ASSERT_FALSE(f.private_value);
      ASSERT_LE(c.stats().size, 4u);
    }
    EXPECT_EQ(c.stats().evictions, 6u);
    int present = 0;
    for (std::uint32_t k = 0; k < 16; ++k)
      if (const TestVal* v = c.get(k)) {
        ++present;
        EXPECT_EQ(v->key, k);
        EXPECT_EQ(v->canary, kAlive);
      }
    EXPECT_EQ(present, 4);
    c.invalidate(9);
    EXPECT_EQ(c.get(9), nullptr);
    EXPECT_EQ(c.get(16), nullptr);  // outside the key space: a miss, not a crash
  }
  d.reclaim();
}

TEST(QsbrCache, EvictedValuesStayReadableUntilTheReaderGoesOffline) {
  CountGuard cg;
  QsbrDomain d;
  {
    Cache c(d, opts(8, 1));
    d.online();
    const TestVal* held = c.fill(0, [] { return new TestVal(0); }, {}).value;
    std::thread([&] {  // another request evicts key 0 by filling key 1 (capacity 1)
      QsbrDomain::Guard g(d);
      c.fill(1, [] { return new TestVal(1); }, {});
    }).join();
    EXPECT_EQ(c.get(0), nullptr);       // unlinked...
    EXPECT_EQ(held->canary, kAlive);    // ...but not freed: we are still online
    EXPECT_EQ(g_freed.load(), 0);
    d.offline();  // grace period over
    EXPECT_EQ(g_freed.load(), 1);
  }
}

// ---------------------------------------------------------------- coalescing, errors, invalidation

TEST(QsbrCache, ConcurrentMissesShareOneLoad) {
  CountGuard cg;
  QsbrDomain d;
  {
    Cache c(d, opts(16, 16));
    std::atomic<int> loads{0};
    std::vector<std::thread> ts;
    std::vector<const TestVal*> got(8);
    for (int t = 0; t < 8; ++t)
      ts.emplace_back([&, t] {
        QsbrDomain::Guard g(d);
        got[static_cast<std::size_t>(t)] = c.fill(
            5,
            [&] {
              ++loads;
              EXPECT_TRUE(eventually([&] { return c.stats().coalesced == 7; }));
              return new TestVal(5);
            },
            {}).value;
      });
    for (auto& t : ts) t.join();
    EXPECT_EQ(loads.load(), 1);
    for (auto* p : got) EXPECT_EQ(p, got[0]);
  }
}

TEST(QsbrCache, LoaderErrorReachesEveryWaiter) {
  CountGuard cg;
  QsbrDomain d;
  {
    Cache c(d, opts(16, 16));
    std::atomic<int> errors{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t)
      ts.emplace_back([&] {
        QsbrDomain::Guard g(d);
        try {
          c.fill(
              3,
              [&]() -> const TestVal* {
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
    QsbrDomain::Guard g(d);
    EXPECT_EQ(c.get(3), nullptr);
    EXPECT_EQ(c.fill(3, [] { return new TestVal(3); }, {}).value->key, 3u);
  }
}

TEST(QsbrCache, InvalidationDetachesAnInFlightLoadSharedWithWaiters) {
  // Loader L holds a load; waiter W joins it; an update invalidates the key; a later request R must
  // run its own load. L's value is rejected (stale) but W uses it, so it must be RETIRED (not freed
  // by L, not leaked) and freed only after W goes offline.
  CountGuard cg;
  QsbrDomain d;
  {
    Cache c(d, opts(16, 16));
    std::promise<void> release;
    auto release_f = release.get_future().share();
    std::promise<void> w_got, w_done;
    auto w_done_f = w_done.get_future().share();
    std::thread loader([&] {
      QsbrDomain::Guard g(d);
      const auto f = c.fill(
          4,
          [&] {
            release_f.wait();
            return new TestVal(4);
          },
          {});
      EXPECT_TRUE(f.rejected);
      EXPECT_FALSE(f.private_value);  // shared with W: retired, not private
    });
    ASSERT_TRUE(eventually([&] { return c.stats().misses >= 1; }));
    std::thread waiter([&] {
      QsbrDomain::Guard g(d);
      const auto f = c.fill(4, [] { return new TestVal(999); }, {});
      EXPECT_TRUE(f.waited);
      w_got.set_value();
      w_done_f.wait();
      EXPECT_EQ(f.value->canary, kAlive);  // still valid: W is online
    });
    ASSERT_TRUE(eventually([&] { return c.stats().coalesced == 1; }));
    c.invalidate(4);
    {
      QsbrDomain::Guard g(d);
      const auto r = c.fill(4, [] { return new TestVal(44); }, {});
      EXPECT_TRUE(r.loaded);
      EXPECT_FALSE(r.waited);
    }
    release.set_value();
    w_got.get_future().wait();
    loader.join();
    w_done.set_value();
    waiter.join();
    QsbrDomain::Guard g(d);
    ASSERT_NE(c.get(4), nullptr);
    EXPECT_EQ(c.get(4)->key, 44u);  // R's fresh value, not the rejected pre-commit one
  }
  d.reclaim();
}

TEST(QsbrCache, StaleFillWithoutWaitersIsPrivateToTheRequest) {
  CountGuard cg;
  QsbrDomain d;
  {
    Cache c(d, opts(16, 16));
    QsbrDomain::Guard g(d);
    const auto f = c.fill(7, [] { return new TestVal(7); }, [&] { c.invalidate(7); });  // update lands mid-load
    EXPECT_TRUE(f.rejected);
    EXPECT_TRUE(f.private_value);
    EXPECT_EQ(c.get(7), nullptr);
    QsbrTraits<TestVal>::destroy(f.value);  // the requester frees it (QsbrAdjacency does this)
  }
}

TEST(QsbrCache, RetireBudgetStopsEvictionWhileAReaderBlocksReclamation) {
  CountGuard cg;
  QsbrDomain d;
  {
    auto o = opts(64, 2);
    o.retire_budget_bytes = 4 * sizeof(TestVal);
    Cache c(d, o);
    std::promise<void> online, done;
    auto done_f = done.get_future().share();
    std::thread blocker([&] {  // an online thread that never moves on (until the end)
      d.online();
      online.set_value();
      done_f.wait();
      d.offline();
    });
    online.get_future().wait();
    {
      QsbrDomain::Guard g(d);
      std::vector<const TestVal*> priv;
      for (std::uint32_t k = 0; k < 40; ++k) {
        const auto f = c.fill(k, [k] { return new TestVal(k); }, {});
        if (f.private_value) priv.push_back(f.value);
        ASSERT_LE(d.retired_bytes(), o.retire_budget_bytes + sizeof(TestVal));
      }
      EXPECT_GT(c.budget_bypasses(), 0u);
      for (auto* p : priv) QsbrTraits<TestVal>::destroy(p);
    }
    done.set_value();
    blocker.join();
  }
  d.reclaim();
}

// ---------------------------------------------------------------- concurrency (ASan/TSan targets)

TEST(QsbrCache, ReadersNeverSeeFreedValuesWhileWritersEvictAndInvalidate) {
  CountGuard cg;
  QsbrDomain d;
  {
    Cache c(d, opts(64, 8));
    std::atomic<bool> stop{false}, bad{false};
    std::vector<std::thread> ts;
    for (int r = 0; r < 6; ++r)
      ts.emplace_back([&, r] {
        std::mt19937_64 rng(static_cast<std::uint64_t>(r));
        std::uniform_int_distribution<std::uint32_t> key(0, 63);
        while (!stop.load()) {
          QsbrDomain::Guard g(d);
          std::vector<const TestVal*> held;
          for (int i = 0; i < 200; ++i)
            if (const TestVal* v = c.get(key(rng))) held.push_back(v);
          for (const TestVal* v : held)  // re-read after other threads had time to evict them
            if (v->canary != kAlive) bad = true;
        }
      });
    for (int w = 0; w < 2; ++w)
      ts.emplace_back([&, w] {
        std::mt19937_64 rng(static_cast<std::uint64_t>(w) + 50);
        std::uniform_int_distribution<std::uint32_t> key(0, 63);
        std::uniform_int_distribution<int> op(0, 3);
        for (int i = 0; i < 20000; ++i) {
          QsbrDomain::Guard g(d);
          const auto k = key(rng);
          if (op(rng) == 0) {
            c.invalidate(k);
          } else {
            const auto f = c.fill(k, [k] { return new TestVal(k); }, {});
            if (f.value->key != k) bad = true;
            if (f.private_value) QsbrTraits<TestVal>::destroy(f.value);
          }
        }
      });
    for (std::size_t i = 6; i < ts.size(); ++i) ts[i].join();
    stop = true;
    for (std::size_t i = 0; i < 6; ++i) ts[i].join();
    EXPECT_FALSE(bad.load());
    EXPECT_GT(d.stats().freed_total, 1000u);  // reclamation actually happened during the run
  }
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
      if (auto dd = pick(rng); dd != v) out.push_back(dd);
    for (auto dd : out) {
      g.dst.push_back(dd);
      g.length_m.push_back(len(rng));
      g.speed_kmph.push_back(static_cast<std::uint8_t>(spd(rng)));
    }
    g.first_out.push_back(static_cast<std::uint32_t>(g.dst.size()));
  }
  g.m = static_cast<std::uint32_t>(g.dst.size());
  return g;
}
}  // namespace

TEST(QsbrCache, EightThreadsRouteOverATinyQsbrBlockCacheAndMatchTheOracle) {
  const auto g = ring_graph(2000, 41);
  const std::uint32_t shift = 5;
  QsbrDomain d;
  QsbrCacheOptions o;
  o.keys = block_count(g.n, shift);
  o.capacity = 6;  // far below a search's working set: constant eviction and reclamation
  QsbrCache<Block> cache(d, o);
  std::atomic<int> mismatches{0};
  std::vector<std::thread> ts;
  for (int t = 0; t < 8; ++t)
    ts.emplace_back([&, t] {
      std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 9);
      std::uniform_int_distribution<std::uint32_t> pick(0, g.n - 1);
      for (int i = 0; i < 40; ++i) {
        const auto s = pick(rng), dd = pick(rng);
        QsbrDomain::Guard online(d);
        QsbrAdjacency<Block> adj(cache, [&](std::uint32_t b) { return Block::from_csr_raw(g, b, shift); }, shift);
        const auto r = dijkstra(g.n, s, dd, adj);
        if (!r.found || r.cost_ms != oracle::shortest_cost(g, s, dd)) ++mismatches;
      }
    });
  for (auto& t : ts) t.join();
  EXPECT_EQ(mismatches.load(), 0);
  EXPECT_GT(d.stats().freed_total, 0u);
}
