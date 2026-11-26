#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "store/db_pool.h"
#include "test_env.h"

using namespace graphion;
using namespace std::chrono_literals;

// 16 threads share 4 connections and each runs 200 prepared queries. Checks that the pool hands
// out each connection to one thread at a time (libmysqlclient would corrupt state otherwise) and
// that nothing fails. Under TSan this also checks our locking.
TEST(DbPool, ConcurrentQueriesThroughSmallPool) {
  REQUIRE_DB();
  DbPool pool(testenv::params(), 4);
  std::atomic<int> ok{0}, errors{0};
  std::vector<std::thread> ts;
  for (int t = 0; t < 16; ++t) {
    ts.emplace_back([&, t] {
      mysql::ensure_thread_init();
      for (int i = 0; i < 200; ++i) {
        auto lease = pool.acquire(5s);
        if (!lease) {
          errors++;
          continue;
        }
        try {
          auto st = (*lease)->prepare("SELECT ? + 1");
          std::vector<mysql::Value> p{mysql::Value{std::int64_t{t * 1000 + i}}};
          st->execute(p);
          std::vector<mysql::Value> row;
          if (st->fetch(row) && std::get<std::int64_t>(row[0]) == t * 1000 + i + 1) {
            ok++;
          } else {
            errors++;
          }
        } catch (const std::exception&) {
          errors++;
        }
      }
    });
  }
  for (auto& th : ts) th.join();
  EXPECT_EQ(errors.load(), 0);
  EXPECT_EQ(ok.load(), 16 * 200);
  auto s = pool.stats();
  EXPECT_LE(s.created, 4u);
  EXPECT_GT(s.waits, 0u);  // 16 threads, 4 connections: some must have waited
}

TEST(DbPool, BrokenConnectionIsReplaced) {
  REQUIRE_DB();
  DbPool pool(testenv::params(), 1);
  unsigned long first_id = 0;
  {
    auto lease = pool.acquire(1s);
    ASSERT_TRUE(lease);
    first_id = (*lease)->server_thread_id();
    mysql::Connection killer(testenv::params());
    killer.execute("KILL CONNECTION " + std::to_string(first_id));
    EXPECT_THROW((*lease)->ping(), mysql::Error);
    EXPECT_TRUE((*lease)->broken());
  }  // returned broken -> discarded
  auto lease = pool.acquire(1s);
  ASSERT_TRUE(lease);
  EXPECT_NE((*lease)->server_thread_id(), first_id);  // a new session
  EXPECT_NO_THROW((*lease)->ping());
  EXPECT_EQ(pool.stats().discarded, 1u);
}

TEST(DbPool, PrewarmOpensConnections) {
  REQUIRE_DB();
  DbPool pool(testenv::params(), 8);
  pool.prewarm(3);
  auto s = pool.stats();
  EXPECT_EQ(s.total, 3u);
  EXPECT_EQ(s.idle, 3u);
}
