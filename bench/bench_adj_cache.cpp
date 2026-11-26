// E4: tier-2 cache lookup cost vs threads (no database). A warm cache holding K hot keys (default 91
// = the IITB graph's blocks); every iteration is one hit: get(key) + read the value, exactly what a
// search does per settled node. Variants:
//
//   BM_Global          CheckedLru: one mutex, exact LRU splice on every hit      (stages 3-5)
//   BM_ShardedExact    16 shards, exclusive lock + splice on every hit           (sharding alone)
//   BM_ShardedSampled  16 shards, shared lock, sampled promotion                 (stage 6 default)
//   BM_OneShardSampled 1 shard, shared lock, sampled promotion                   (the read-lock alone)
//   BM_Qsbr            QSBR table: one atomic load per hit, no lock, no refcount  (stage 7 default);
//                      each thread re-enters its online section every 4,096 lookups (~one route)
//
// Reported per variant and thread count: time per lookup (real time, all threads together) and
// items_per_second = total lookups per second across threads.

#include <benchmark/benchmark.h>

#include <array>
#include <cstdint>
#include <memory>

#include "cache/checked_lru.h"
#include "cache/qsbr_cache.h"
#include "cache/sharded_lru.h"

using namespace graphion;

namespace {
using V = std::array<std::uint32_t, 16>;
}  // namespace

template <>
struct graphion::QsbrTraits<V> {
  static void destroy(const V* p) noexcept { delete p; }
  static std::size_t bytes(const V*) noexcept { return sizeof(V); }
};

namespace {

constexpr std::uint32_t kKeys = 91;

std::unique_ptr<QsbrDomain> g_dom;
std::unique_ptr<QsbrCache<V>> g_qsbr;

void SetupQsbr(const benchmark::State&) {
  g_dom = std::make_unique<QsbrDomain>();
  QsbrCacheOptions o;
  o.keys = kKeys;
  o.capacity = 2048;
  g_qsbr = std::make_unique<QsbrCache<V>>(*g_dom, o);
  QsbrDomain::Guard online(*g_dom);
  for (std::uint32_t k = 0; k < kKeys; ++k) g_qsbr->fill(k, [k] { return new V{k}; }, {});
}
void TeardownQsbr(const benchmark::State&) {
  g_qsbr.reset();
  g_dom.reset();
}

void BM_LookupQsbr(benchmark::State& st) {
  std::uint64_t x = 0x9E3779B97F4A7C15ull ^ (static_cast<std::uint64_t>(st.thread_index()) * 0xD1B54A32D192ED03ull);
  std::uint64_t sum = 0;
  std::uint32_t in_section = 0;
  g_dom->online();
  for (auto _ : st) {
    if (++in_section == 4096) {  // end one "request", start the next
      g_dom->offline();
      g_dom->online();
      in_section = 0;
    }
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    const auto key = static_cast<std::uint32_t>(x % kKeys);
    const V* v = g_qsbr->get(key);
    if (!v) {  // cannot happen (all keys filled, nothing evicts); keeps -Wnull-dereference honest
      st.SkipWithError("unexpected miss");
      break;
    }
    sum += (*v)[0];
  }
  g_dom->offline();
  benchmark::DoNotOptimize(sum);
  st.SetItemsProcessed(st.iterations());
}
BENCHMARK(BM_LookupQsbr)->Name("BM_Qsbr")->Setup(SetupQsbr)->Teardown(TeardownQsbr)->ThreadRange(1, 16)->UseRealTime()->MinTime(0.5);

std::unique_ptr<UnitCache<V>> g_cache;

void fill_cache(UnitCache<V>& c) {
  for (std::uint32_t k = 0; k < kKeys; ++k) {
    auto v = std::make_shared<const V>(V{k});
    c.fill(k, [&] { return v; }, {});
  }
}

void SetupGlobal(const benchmark::State&) {
  g_cache = std::make_unique<CheckedLru<V>>(2048);
  fill_cache(*g_cache);
}
template <std::size_t Shards, bool Sampled>
void SetupSharded(const benchmark::State&) {
  ShardedCacheOptions o;
  o.capacity = 2048;
  o.shards = Shards;
  o.sampled_promotion = Sampled;
  g_cache = std::make_unique<ShardedLru<V>>(o);
  fill_cache(*g_cache);
}
void Teardown(const benchmark::State&) { g_cache.reset(); }

void BM_Lookup(benchmark::State& st) {
  // Per-thread xorshift: no shared RNG state.
  std::uint64_t x = 0x9E3779B97F4A7C15ull ^ (static_cast<std::uint64_t>(st.thread_index()) * 0xD1B54A32D192ED03ull);
  std::uint64_t sum = 0;
  for (auto _ : st) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    const auto key = static_cast<std::uint32_t>(x % kKeys);
    auto v = g_cache->get(key);
    sum += (*v)[0];
  }
  benchmark::DoNotOptimize(sum);
  st.SetItemsProcessed(st.iterations());
}

#define LOOKUP_BENCH(NAME, SETUP)                                                                     \
  BENCHMARK(BM_Lookup)->Name(NAME)->Setup(SETUP)->Teardown(Teardown)->ThreadRange(1, 16)->UseRealTime() \
      ->MinTime(0.5)

LOOKUP_BENCH("BM_Global", SetupGlobal);
LOOKUP_BENCH("BM_ShardedExact", (SetupSharded<16, false>));
LOOKUP_BENCH("BM_ShardedSampled", (SetupSharded<16, true>));
LOOKUP_BENCH("BM_OneShardSampled", (SetupSharded<1, true>));

}  // namespace

BENCHMARK_MAIN();
