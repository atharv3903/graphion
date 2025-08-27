// Deterministic reproduction of the stale-fill race (scope item #2), without timing luck:
//
//   reader thread                         writer (main thread)
//   ---------------------------------     ------------------------------------
//   miss on node 7, take ticket
//   load(7) -> reads OLD edges
//   [hook: signal "loaded", wait]  ---->  commit new speed in the "database"
//                                         invalidate(7)            (nothing cached yet)
//                                  <----  signal "go"
//   insert(7, OLD edges, ticket)
//
// With the epoch check the insert is rejected and the next read sees the NEW value.
// Without it (v1 behaviour) the OLD value is cached and served afterwards: the bug.

#include <gtest/gtest.h>

#include <atomic>
#include <future>
#include <thread>

#include "cache/adj_cache.h"
#include "search/adjacency.h"

using namespace graphion;

namespace {

struct FakeDb {
  std::atomic<std::uint32_t> cost{100};  // "row" for node 7's only edge
  AdjList load(std::uint32_t) const { return AdjList{AdjEdge{8, cost.load(), 10, 0}}; }
};

// Runs the interleaving above; returns the cost that a later lookup serves from the cache path.
std::uint32_t run_race(bool epoch_checked) {
  AdjCache cache(16, epoch_checked);
  FakeDb db;
  std::promise<void> loaded, go;
  auto go_f = go.get_future().share();

  std::thread reader([&] {
    CachingAdjacency adj(cache, [&](std::uint32_t n) { return db.load(n); });
    adj.after_load_hook = [&](std::uint32_t) {
      loaded.set_value();
      go_f.wait();
    };
    const auto v = adj.neighbors(7);
    EXPECT_EQ((*v)[0].cost_ms, 100u);  // this request legitimately used what it read
  });

  loaded.get_future().wait();  // reader has read the OLD row and is about to insert
  db.cost = 200;               // writer commits...
  cache.invalidate(7);         // ...then invalidates (correct order: after commit)
  go.set_value();
  reader.join();

  // A later request: what does the cache path return?
  CachingAdjacency later(cache, [&](std::uint32_t n) { return db.load(n); });
  return (*later.neighbors(7))[0].cost_ms;
}

}  // namespace

TEST(StaleFillRace, WithEpochCheckTheStaleFillIsRejected) {
  EXPECT_EQ(run_race(/*epoch_checked=*/true), 200u);  // fresh value
}

TEST(StaleFillRace, WithoutTheCheckTheBugReproduces) {
  // Documents v1's behaviour: the old value is cached and served after the update.
  EXPECT_EQ(run_race(/*epoch_checked=*/false), 100u);
}
