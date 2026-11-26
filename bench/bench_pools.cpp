// Microbenchmarks for the stage 1 concurrency primitives (no database involved).
//
// BM_PoolAcquireRelease/<capacity>/threads:N
//   Cost of one acquire+release when N threads share a pool. capacity 64 >= threads: measures pure
//   mutex contention. capacity 4 < threads: threads also wait for each other (pool exhaustion).
//   This is the baseline the sharded designs in stage 6 are compared against.
//
// BM_WorkerHandoff
//   Round trip of handing one task to the worker pool and waiting for it: the fixed overhead every
//   blocking request pays for leaving the event-loop thread.

#include <benchmark/benchmark.h>

#include <future>
#include <memory>

#include "util/blocking_pool.h"
#include "util/worker_pool.h"

using graphion::BlockingPool;
using graphion::WorkerPool;
using namespace std::chrono_literals;

namespace {

struct Dummy {
  int value = 0;
};

std::unique_ptr<BlockingPool<Dummy>> g_pool;

void PoolSetup(const benchmark::State& st) {
  g_pool = std::make_unique<BlockingPool<Dummy>>(static_cast<std::size_t>(st.range(0)),
                                                 [] { return std::make_unique<Dummy>(); });
}
void PoolTeardown(const benchmark::State&) { g_pool.reset(); }

void BM_PoolAcquireRelease(benchmark::State& st) {
  for (auto _ : st) {
    auto lease = g_pool->acquire(10s);
    benchmark::DoNotOptimize(lease->get());
  }
  st.SetItemsProcessed(st.iterations());
}
BENCHMARK(BM_PoolAcquireRelease)
    ->Setup(PoolSetup)
    ->Teardown(PoolTeardown)
    ->Arg(64)
    ->Arg(4)
    ->ThreadRange(1, 16)
    ->UseRealTime();

void BM_WorkerHandoff(benchmark::State& st) {
  WorkerPool pool(static_cast<std::size_t>(st.range(0)), 1024);
  for (auto _ : st) {
    std::promise<void> done;
    auto f = done.get_future();
    pool.try_submit([&done] { done.set_value(); });
    f.wait();
  }
  st.SetItemsProcessed(st.iterations());
}
BENCHMARK(BM_WorkerHandoff)->Arg(1)->Arg(8)->UseRealTime();

}  // namespace

BENCHMARK_MAIN();
