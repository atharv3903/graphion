#pragma once
// ShardedLru<V> (stage 6, scope item #4): the tier-2 cache without one global lock.
//
// Why: with the whole graph cached, stages 3-5 measured that 8 threads route SLOWER than 1. Every
// one of a search's ~5,800 lookups takes the single mutex and writes shared state (the LRU splice).
//
// What changes (each is switchable, so E4 can measure them one at a time):
//   1. Shards.  key % N picks one of N shards (default 16), each with its own lock, map and LRU
//      list, each on its own cache lines (alignas(64)): threads touching different shards never
//      write the same line.
//   2. Shared-lock reads.  A hit takes the shard's lock in SHARED mode and writes nothing shared
//      except one relaxed store of a coarse timestamp into the entry. Readers do not block readers.
//      (A reader-writer lock's shared acquire is still an atomic write to the lock word: the
//      remaining contention that stage 7 removes.)
//   3. Sampled promotion.  A hit moves its entry to the LRU head (exclusive lock) only if the entry
//      was last promoted more than `promote_gap_ticks` (~1 ms each) ago. Eviction still takes the
//      list tail, so the policy is LRU with bounded recency staleness; a hot entry costs at most one
//      exclusive acquire per gap instead of one per lookup. Off = promote on every hit (exclusive).
//   4. Miss coalescing.  Concurrent misses on one key share ONE load: the first registers an
//      in-flight future and loads; the others wait on it outside the lock. One DB query per block
//      regardless of how many searches need it.
//
// Correctness of coalescing with updates: a request that joins a load which started BEFORE an
// update committed would receive old edges while its route carries the NEW epoch, so a stale route
// could be cached. Therefore invalidate(key) also detaches the key's in-flight load: later misses
// start a fresh load (that reads the committed row); only requests that joined before the
// invalidation (whose routes carry the old epoch and are not cached) get the old load's result.
//
// The epoch-checked fill (#2) is unchanged in substance: ticket = global invalidation sequence read
// before the load; invalidate() records its sequence in a per-shard stripe; insert rejects a fill
// whose ticket is older than its stripe. A stripe collision causes a needless reject, never a stale accept.
//
// Capacity is split evenly across shards (ceil(capacity / N) each), so each shard runs its own LRU:
// with very small capacities (e.g. 16 entries over 16 shards = 1 each) the effective policy is much
// worse than one global LRU. Use fewer shards for small caches (measured in stage 6).

#include <time.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "cache/unit_cache.h"

namespace graphion {

struct ShardedCacheOptions {
  std::size_t capacity = 2048;
  std::size_t shards = 16;
  bool sampled_promotion = true;
  std::uint32_t promote_gap_ticks = 1;  // 1 tick = 2^20 ns ~ 1.05 ms
  bool coalesce_misses = true;
  bool epoch_checked_fills = true;
};

template <class V>
class ShardedLru final : public UnitCache<V> {
 public:
  using Value = std::shared_ptr<const V>;
  using Fill = typename UnitCache<V>::Fill;

  explicit ShardedLru(ShardedCacheOptions o = {})
      : opt_(normalise(o)), shards_(new Shard[opt_.shards]) {
    const std::size_t per = (opt_.capacity + opt_.shards - 1) / opt_.shards;
    for (std::size_t i = 0; i < opt_.shards; ++i) {
      shards_[i].cap = per;
      shards_[i].index.reserve(per * 2);
    }
  }

  Value get(std::uint32_t key) override {
    Shard& s = shard(key);
    if (!opt_.sampled_promotion) {  // exact LRU per shard: every hit mutates the list (exclusive)
      std::unique_lock lk(s.mu);
      auto it = s.index.find(key);
      if (it == s.index.end()) {
        s.misses.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
      }
      s.lru.splice(s.lru.begin(), s.lru, it->second);
      ++s.promotions;
      return it->second->value;
    }
    Value v;
    {
      std::shared_lock lk(s.mu);
      auto it = s.index.find(key);
      if (it == s.index.end()) {
        s.misses.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
      }
      Entry& e = *it->second;
      v = e.value;
      const std::uint32_t now = tick();
      if (now - e.touched.load(std::memory_order_relaxed) <= opt_.promote_gap_ticks) return v;  // recent enough
    }
    promote(s, key);
    return v;
  }

  Fill fill(std::uint32_t key, const std::function<Value()>& load, const std::function<void()>& after_load) override {
    Shard& s = shard(key);
    Fill f;
    std::promise<Value> mine;
    std::shared_future<Value> theirs;
    std::uint64_t my_id = 0;
    if (opt_.coalesce_misses) {
      std::unique_lock lk(s.mu);
      if (auto it = s.index.find(key); it != s.index.end()) {  // filled while we were missing
        f.value = it->second->value;
        return f;
      }
      if (auto in = s.inflight.find(key); in != s.inflight.end()) {
        theirs = in->second.future;
        ++s.coalesced;
      } else {
        my_id = ++s.next_load_id;
        s.inflight.emplace(key, InFlight{mine.get_future().share(), my_id});
      }
    }
    if (theirs.valid()) {  // someone else is loading it: wait outside the lock (rethrows their error)
      f.value = theirs.get();
      f.waited = true;
      return f;
    }

    const std::uint64_t ticket = inval_seq_.load(std::memory_order_acquire);  // BEFORE the load
    try {
      f.value = load();
    } catch (...) {
      if (opt_.coalesce_misses) {
        {
          std::unique_lock lk(s.mu);
          erase_inflight_if_mine(s, key, my_id);
        }
        mine.set_exception(std::current_exception());
      }
      throw;
    }
    f.loaded = true;
    if (after_load) after_load();
    {
      Value evicted;
      std::unique_lock lk(s.mu);
      ++s.loads;
      f.rejected = !insert_locked(s, key, f.value, ticket, evicted);
      if (opt_.coalesce_misses) erase_inflight_if_mine(s, key, my_id);
    }
    if (opt_.coalesce_misses) mine.set_value(f.value);
    return f;
  }

  // Direct insert (tests, and the non-coalescing path's semantics): false = rejected as stale.
  bool insert(std::uint32_t key, Value v, std::uint64_t ticket) {
    Shard& s = shard(key);
    Value evicted;
    std::unique_lock lk(s.mu);
    return insert_locked(s, key, std::move(v), ticket, evicted);
  }
  std::uint64_t fill_ticket() const noexcept { return inval_seq_.load(std::memory_order_acquire); }

  void invalidate(std::uint32_t key) override {
    Shard& s = shard(key);
    Value dropped;
    std::unique_lock lk(s.mu);
    const std::uint64_t seq = inval_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
    s.slot_seq[stripe(key)] = seq;
    ++s.invalidations;
    s.inflight.erase(key);  // later misses must not join a load that may predate the commit
    if (auto it = s.index.find(key); it != s.index.end()) {
      dropped = std::move(it->second->value);
      s.lru.erase(it->second);
      s.index.erase(it);
    }
  }

  void clear() override {
    for (std::size_t i = 0; i < opt_.shards; ++i) {
      std::list<Entry> old;
      std::unique_lock lk(shards_[i].mu);
      old.swap(shards_[i].lru);
      shards_[i].index.clear();
    }
  }

  CacheStats stats() const override {
    CacheStats t;
    for (std::size_t i = 0; i < opt_.shards; ++i) {
      const Shard& s = shards_[i];
      std::shared_lock lk(s.mu);
      t.misses += s.misses.load(std::memory_order_relaxed);
      t.inserts += s.inserts;
      t.evictions += s.evictions;
      t.invalidations += s.invalidations;
      t.stale_rejects += s.stale_rejects;
      t.loads += s.loads;
      t.coalesced += s.coalesced;
      t.promotions += s.promotions;
      t.size += s.lru.size();
    }
    t.capacity = capacity();
    return t;
  }

  std::size_t capacity() const noexcept override { return shards_[0].cap * opt_.shards; }
  std::size_t shard_count() const noexcept { return opt_.shards; }
  const ShardedCacheOptions& options() const noexcept { return opt_; }

  // Test hook: entries currently in-flight in key's shard.
  std::size_t inflight_count(std::uint32_t key) const {
    const Shard& s = shard(key);
    std::shared_lock lk(s.mu);
    return s.inflight.size();
  }

 private:
  static constexpr std::size_t kStripes = 64;  // per shard

  struct Entry {
    Entry(std::uint32_t k, Value v, std::uint32_t t) : key(k), value(std::move(v)), touched(t) {}
    std::uint32_t key;
    Value value;
    std::atomic<std::uint32_t> touched;  // tick of the last promotion (relaxed: a hint, not a fact)
  };
  struct InFlight {
    std::shared_future<Value> future;
    std::uint64_t id;
  };
  struct alignas(64) Shard {
    mutable std::shared_mutex mu;
    std::list<Entry> lru;  // front = most recently promoted
    std::unordered_map<std::uint32_t, typename std::list<Entry>::iterator> index;
    std::unordered_map<std::uint32_t, InFlight> inflight;
    std::array<std::uint64_t, kStripes> slot_seq{};
    std::size_t cap = 1;
    std::uint64_t next_load_id = 0;
    // Written under the exclusive lock (slow paths only):
    std::uint64_t inserts = 0, evictions = 0, invalidations = 0, stale_rejects = 0, loads = 0, coalesced = 0, promotions = 0;
    // Written under the shared lock on a miss: atomic (misses are rare once warm).
    std::atomic<std::uint64_t> misses{0};
  };

  static ShardedCacheOptions normalise(ShardedCacheOptions o) {
    if (o.shards == 0) o.shards = 1;
    if (o.capacity == 0) o.capacity = 1;
    return o;
  }
  // Coarse timestamp for sampled promotion, read on EVERY hit, so it must be cheap.
  // CLOCK_MONOTONIC_COARSE is served from the vDSO without reading the hardware counter (~4 ms
  // resolution at HZ=250, ample for a ~1 ms promotion gap). steady_clock::now() cost ~35 ns per hit
  // here and made the single-thread lookup 5x slower than the global mutex (stage 6, P2).
  static std::uint32_t tick() noexcept {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
    const auto ns = static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<std::uint64_t>(ts.tv_nsec);
    return static_cast<std::uint32_t>(ns >> 20);
  }
  Shard& shard(std::uint32_t key) noexcept { return shards_[key % opt_.shards]; }
  const Shard& shard(std::uint32_t key) const noexcept { return shards_[key % opt_.shards]; }
  std::size_t stripe(std::uint32_t key) const noexcept { return (key / opt_.shards) % kStripes; }

  void promote(Shard& s, std::uint32_t key) {
    std::unique_lock lk(s.mu);
    auto it = s.index.find(key);
    if (it == s.index.end()) return;  // evicted or invalidated meanwhile
    it->second->touched.store(tick(), std::memory_order_relaxed);
    s.lru.splice(s.lru.begin(), s.lru, it->second);
    ++s.promotions;
  }

  bool insert_locked(Shard& s, std::uint32_t key, Value v, std::uint64_t ticket, Value& evicted) {
    if (opt_.epoch_checked_fills && s.slot_seq[stripe(key)] > ticket) {
      ++s.stale_rejects;
      return false;
    }
    if (auto it = s.index.find(key); it != s.index.end()) {
      it->second->value = std::move(v);
      it->second->touched.store(tick(), std::memory_order_relaxed);
      s.lru.splice(s.lru.begin(), s.lru, it->second);
      return true;
    }
    s.lru.emplace_front(key, std::move(v), tick());
    s.index.emplace(key, s.lru.begin());
    ++s.inserts;
    if (s.lru.size() > s.cap) {
      Entry& victim = s.lru.back();
      s.index.erase(victim.key);
      evicted = std::move(victim.value);
      s.lru.pop_back();
      ++s.evictions;
    }
    return true;
  }

  static void erase_inflight_if_mine(Shard& s, std::uint32_t key, std::uint64_t id) {
    auto in = s.inflight.find(key);
    if (in != s.inflight.end() && in->second.id == id) s.inflight.erase(in);
  }

  const ShardedCacheOptions opt_;
  std::unique_ptr<Shard[]> shards_;
  std::atomic<std::uint64_t> inval_seq_{0};
};

}  // namespace graphion
