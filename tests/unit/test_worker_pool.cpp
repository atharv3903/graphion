#include "util/worker_pool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <future>
#include <latch>
#include <set>
#include <stdexcept>

using graphion::WorkerPool;
using namespace std::chrono_literals;

TEST(WorkerPool, RunsAllTasks) {
  std::atomic<int> sum{0};
  {
    WorkerPool pool(4, 1000);
    for (int i = 1; i <= 100; ++i) ASSERT_TRUE(pool.try_submit([&sum, i] { sum += i; }));
    pool.shutdown();  // drains the queue before joining
    EXPECT_EQ(pool.stats().completed, 100u);
  }
  EXPECT_EQ(sum.load(), 5050);
}

TEST(WorkerPool, RejectsWhenQueueFull) {
  WorkerPool pool(1, 2);
  std::latch blocker(1);
  std::promise<void> started;
  // Occupy the only worker so queued tasks stay queued.
  ASSERT_TRUE(pool.try_submit([&] {
    started.set_value();
    blocker.wait();
  }));
  started.get_future().wait();
  EXPECT_TRUE(pool.try_submit([] {}));
  EXPECT_TRUE(pool.try_submit([] {}));
  EXPECT_FALSE(pool.try_submit([] {}));  // capacity 2 reached
  EXPECT_EQ(pool.stats().rejected, 1u);
  blocker.count_down();
  pool.shutdown();
  EXPECT_EQ(pool.stats().completed, 3u);
}

TEST(WorkerPool, RejectsAfterShutdown) {
  WorkerPool pool(2, 10);
  pool.shutdown();
  EXPECT_FALSE(pool.try_submit([] {}));
}

TEST(WorkerPool, OnStartRunsOncePerThread) {
  std::mutex mu;
  std::set<std::size_t> seen;
  {
    WorkerPool pool(6, 10, [&](std::size_t idx) {
      std::lock_guard lk(mu);
      seen.insert(idx);
    });
    pool.shutdown();
  }
  EXPECT_EQ(seen.size(), 6u);
}

TEST(WorkerPool, ThrowingTaskDoesNotKillWorker) {
  WorkerPool pool(1, 10);
  ASSERT_TRUE(pool.try_submit([] { throw std::runtime_error("boom"); }));
  std::promise<int> p;
  ASSERT_TRUE(pool.try_submit([&p] { p.set_value(7); }));
  auto f = p.get_future();
  ASSERT_EQ(f.wait_for(2s), std::future_status::ready);
  EXPECT_EQ(f.get(), 7);
  pool.shutdown();
  EXPECT_EQ(pool.stats().failed, 1u);
}

TEST(WorkerPool, ShutdownIsIdempotent) {
  WorkerPool pool(2, 10);
  pool.shutdown();
  pool.shutdown();
  SUCCEED();
}
