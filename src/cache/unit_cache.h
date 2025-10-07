#pragma once
// UnitCache<V>: what the adjacency sources need from a tier-2 cache, independent of how it locks.
// Two implementations (stage 6):
//   CheckedLru<V>  one mutex, exact LRU                      (stages 3-5; kept as the baseline)
//   ShardedLru<V>  16 shards, shared-lock reads, sampled      (stage 6, scope item #4)
//                  promotion, miss coalescing
//
// The miss path is one call, fill(): take the fill ticket, load, insert with the epoch check (#2).
// A coalescing implementation may instead wait for another thread that is already loading the key.

#include <cstdint>
#include <functional>
#include <memory>

namespace graphion {

struct CacheStats {
  std::uint64_t hits = 0;            // counted by CheckedLru only (ShardedLru keeps hits off the shared path)
  std::uint64_t misses = 0, inserts = 0, evictions = 0, invalidations = 0, stale_rejects = 0;
  std::uint64_t loads = 0;           // fill() calls that ran the loader
  std::uint64_t coalesced = 0;       // fill() calls that waited for another thread's load instead
  std::uint64_t promotions = 0;      // LRU moves to the head (ShardedLru: sampled)
  std::size_t size = 0, capacity = 0;
};

template <class V>
class UnitCache {
 public:
  using Value = std::shared_ptr<const V>;

  struct Fill {
    Value value;            // never null
    bool loaded = false;    // this call ran the loader (= one DB query)
    bool waited = false;    // this call received another thread's load (coalesced)
    bool rejected = false;  // the insert was refused by the epoch check (value still usable)
  };

  virtual ~UnitCache() = default;
  virtual Value get(std::uint32_t key) = 0;  // nullptr on miss
  // Miss path. `after_load` (may be empty) runs after the load and before the insert: test hook.
  virtual Fill fill(std::uint32_t key, const std::function<Value()>& load, const std::function<void()>& after_load) = 0;
  virtual void invalidate(std::uint32_t key) = 0;  // call AFTER the DB change committed
  virtual void clear() = 0;
  virtual CacheStats stats() const = 0;
  virtual std::size_t capacity() const noexcept = 0;
};

}  // namespace graphion
