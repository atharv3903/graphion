#include "util/blocking_pool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <stdexcept>
#include <thread>
#include <vector>

using graphion::BlockingPool;
using namespace std::chrono_literals;

namespace {
struct Item {
  int id;
  bool broken = false;
};

BlockingPool<Item>::Factory counting_factory(std::atomic<int>& next) {
  return [&next] { return std::make_unique<Item>(Item{next++}); };
}
}  // namespace

TEST(BlockingPool, CreatesLazilyAndReuses) {
  std::atomic<int> next{0};
  BlockingPool<Item> pool(4, counting_factory(next));
  EXPECT_EQ(pool.stats().total, 0u);  // nothing created up front
  int first_id;
  {
    auto a = pool.acquire(10ms);
    ASSERT_TRUE(a);
    first_id = (*a)->id;
  }  // returned
  auto b = pool.acquire(10ms);
  ASSERT_TRUE(b);
  EXPECT_EQ((*b)->id, first_id);  // same object reused, not a new one
  EXPECT_EQ(pool.stats().created, 1u);
}

TEST(BlockingPool, NeverExceedsCapacityAndTimesOut) {
  std::atomic<int> next{0};
  BlockingPool<Item> pool(2, counting_factory(next));
  auto a = pool.acquire(10ms);
  auto b = pool.acquire(10ms);
  ASSERT_TRUE(a && b);
  const auto t0 = std::chrono::steady_clock::now();
  auto c = pool.acquire(30ms);
  const auto waited = std::chrono::steady_clock::now() - t0;
  EXPECT_FALSE(c);
  EXPECT_GE(waited, 30ms);
  auto s = pool.stats();
  EXPECT_EQ(s.total, 2u);
  EXPECT_EQ(s.timeouts, 1u);
}

TEST(BlockingPool, WaiterIsWokenWhenItemReturned) {
  std::atomic<int> next{0};
  BlockingPool<Item> pool(1, counting_factory(next));
  auto held = pool.acquire(10ms);
  ASSERT_TRUE(held);
  std::thread releaser([&] {
    std::this_thread::sleep_for(20ms);
    held.reset();  // destroys the Lease -> returns the item
  });
  auto got = pool.acquire(2s);
  releaser.join();
  EXPECT_TRUE(got);
  EXPECT_EQ(pool.stats().waits, 1u);
}

TEST(BlockingPool, NonReusableItemsAreDestroyedAndSlotFreed) {
  std::atomic<int> next{0};
  BlockingPool<Item> pool(1, counting_factory(next), [](const Item& it) { return !it.broken; });
  {
    auto a = pool.acquire(10ms);
    ASSERT_TRUE(a);
    (*a)->broken = true;  // e.g. the connection saw "server has gone away"
  }
  auto b = pool.acquire(10ms);
  ASSERT_TRUE(b);
  EXPECT_EQ((*b)->id, 1);  // a fresh object, not the broken one
  auto s = pool.stats();
  EXPECT_EQ(s.discarded, 1u);
  EXPECT_EQ(s.created, 2u);
}

TEST(BlockingPool, ExplicitDiscard) {
  std::atomic<int> next{0};
  BlockingPool<Item> pool(1, counting_factory(next));
  auto a = pool.acquire(10ms);
  ASSERT_TRUE(a);
  a->discard();
  EXPECT_FALSE(*a);  // lease no longer holds the item
  EXPECT_EQ(pool.stats().total, 0u);
}

TEST(BlockingPool, FactoryExceptionReleasesReservedSlot) {
  int calls = 0;
  BlockingPool<Item> pool(1, [&calls]() -> std::unique_ptr<Item> {
    if (calls++ == 0) throw std::runtime_error("db down");
    return std::make_unique<Item>(Item{42});
  });
  EXPECT_THROW(pool.acquire(10ms), std::runtime_error);
  EXPECT_EQ(pool.stats().total, 0u);  // the failed creation did not leak a slot
  auto a = pool.acquire(10ms);
  ASSERT_TRUE(a);
  EXPECT_EQ((*a)->id, 42);
}

// Many threads hammer a small pool; at no instant may two threads hold the same item,
// and the number of items in use may never exceed capacity. Run under TSan to check the locking.
TEST(BlockingPool, ConcurrentStressExclusiveOwnership) {
  constexpr int kCapacity = 4, kThreads = 16, kIters = 2000;
  std::atomic<int> next{0};
  BlockingPool<Item> pool(kCapacity, counting_factory(next));
  std::atomic<int> in_use{0}, max_in_use{0};
  std::vector<std::atomic<int>> holders(kCapacity * 4);
  std::atomic<int> violations{0};

  std::vector<std::thread> ts;
  for (int t = 0; t < kThreads; ++t) {
    ts.emplace_back([&] {
      for (int i = 0; i < kIters; ++i) {
        auto lease = pool.acquire(5s);
        ASSERT_TRUE(lease);
        const int now = in_use.fetch_add(1) + 1;
        int prev = max_in_use.load();
        while (now > prev && !max_in_use.compare_exchange_weak(prev, now)) {}
        if (holders[static_cast<std::size_t>((*lease)->id)].fetch_add(1) != 0) violations++;
        holders[static_cast<std::size_t>((*lease)->id)].fetch_sub(1);
        in_use.fetch_sub(1);
      }
    });
  }
  for (auto& t : ts) t.join();
  EXPECT_EQ(violations.load(), 0);
  EXPECT_LE(max_in_use.load(), kCapacity);
  EXPECT_LE(pool.stats().created, static_cast<std::uint64_t>(kCapacity));
}
