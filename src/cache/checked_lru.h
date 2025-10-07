#pragma once
// CheckedLru<V>: key (uint32) -> shared_ptr<const V>, LRU, fixed capacity, ONE mutex, with
// epoch-checked fills (scope item #2). Used for both adjacency-cache granularities (stage 5):
//
//   AdjCache   = CheckedLru<AdjList>   key = node id,  one entry = one node's out-edges (v1 design)
//   BlockCache = CheckedLru<Block>     key = block id, one entry = out-edges of 128 consecutive nodes
//
// Making both the same code is deliberate: the stage 5 comparison (E2) then differs ONLY in the
// unit of caching, not in locking, eviction policy or bookkeeping. Sharding (stage 6) and lock-free
// reads (stage 7) change this class later.
//
// Values are immutable `shared_ptr<const V>`: a reader keeps its pointer even if the entry is
// evicted or invalidated meanwhile, so no reader ever sees freed memory (reclamation by reference
// count; stage 7 replaces it with QSBR).
//
// ---- The stale-fill race (scope item #2) and its fix ------------------------------------------
// Race in v1:  reader R misses key k and reads k's edges from MySQL (old values)
//              writer W commits an update to an edge in k, then invalidates k (nothing cached yet)
//              R inserts the OLD edges  ->  stale forever (until evicted)
// Fix ("epoch-checked fill"): R takes a ticket = current invalidation sequence number BEFORE its DB
// read. invalidate(k) increments the sequence and records it in a slot for k. R's insert is rejected
// if k's slot holds a sequence newer than R's ticket. Argument: W invalidates only after its commit;
// if R's read missed W's commit, R's read started before the commit, hence before the invalidation,
// hence R's ticket is older than the invalidation's sequence -> rejected. If R's read saw the commit,
// accepting it is correct (and rejecting it would merely cost one extra DB read later).
// Slots are striped (key mod 1024) to keep memory constant: a collision can only cause a needless
// rejection, never a stale accept.

#include <array>
#include <functional>
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "cache/unit_cache.h"

namespace graphion {

template <class V>
class CheckedLru final : public UnitCache<V> {
 public:
  using Stats = CacheStats;
  using Value = std::shared_ptr<const V>;
  using Fill = typename UnitCache<V>::Fill;

  explicit CheckedLru(std::size_t capacity = 2048, bool epoch_checked_fills = true)
      : capacity_(capacity == 0 ? 1 : capacity), checked_(epoch_checked_fills) {
    index_.reserve(capacity_ * 2);
  }

  // Miss path of stages 3-5: ticket BEFORE the load, then an epoch-checked insert. No coalescing:
  // concurrent misses on one key each run the loader.
  Fill fill(std::uint32_t key, const std::function<Value()>& load, const std::function<void()>& after_load) override {
    const std::uint64_t ticket = fill_ticket();
    Fill f;
    f.value = load();
    f.loaded = true;
    {
      std::lock_guard lk(mu_);
      ++stats_.loads;
    }
    if (after_load) after_load();
    f.rejected = !insert(key, f.value, ticket);
    return f;
  }

  // nullptr on miss; counts hit/miss; refreshes the LRU position on a hit.
  Value get(std::uint32_t key) override {
    std::lock_guard lk(mu_);
    auto it = index_.find(key);
    if (it == index_.end()) {
      ++stats_.misses;
      return nullptr;
    }
    ++stats_.hits;
    lru_.splice(lru_.begin(), lru_, it->second);  // move to front: O(1), iterators stay valid
    return it->second->second;
  }

  std::uint64_t fill_ticket() const noexcept { return inval_seq_.load(std::memory_order_acquire); }

  // false = rejected as possibly stale (see the header comment).
  bool insert(std::uint32_t key, Value v, std::uint64_t ticket) {
    Value evicted;  // destroyed after the lock is released (declared before the guard)
    std::lock_guard lk(mu_);
    if (checked_ && slot_seq_[key % kSlots] > ticket) {
      ++stats_.stale_rejects;
      return false;
    }
    auto it = index_.find(key);
    if (it != index_.end()) {  // another thread filled it first: keep the newer value, refresh position
      it->second->second = std::move(v);
      lru_.splice(lru_.begin(), lru_, it->second);
      return true;
    }
    lru_.emplace_front(key, std::move(v));
    index_.emplace(key, lru_.begin());
    ++stats_.inserts;
    if (lru_.size() > capacity_) {
      auto& victim = lru_.back();
      index_.erase(victim.first);
      evicted = std::move(victim.second);
      lru_.pop_back();
      ++stats_.evictions;
    }
    return true;
  }

  // Call AFTER the DB change committed.
  void invalidate(std::uint32_t key) override {
    Value dropped;
    std::lock_guard lk(mu_);
    const std::uint64_t seq = inval_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
    slot_seq_[key % kSlots] = seq;
    ++stats_.invalidations;
    auto it = index_.find(key);
    if (it != index_.end()) {
      dropped = std::move(it->second->second);
      lru_.erase(it->second);
      index_.erase(it);
    }
  }

  void clear() override {
    std::list<Entry> old;
    std::lock_guard lk(mu_);
    old.swap(lru_);  // values freed after unlock
    index_.clear();
  }

  Stats stats() const override {
    std::lock_guard lk(mu_);
    Stats s = stats_;
    s.size = lru_.size();
    s.capacity = capacity_;
    return s;
  }

  std::size_t capacity() const noexcept override { return capacity_; }

 private:
  static constexpr std::size_t kSlots = 1024;
  using Entry = std::pair<std::uint32_t, Value>;

  const std::size_t capacity_;
  const bool checked_;
  mutable std::mutex mu_;
  std::list<Entry> lru_;  // front = most recently used
  std::unordered_map<std::uint32_t, typename std::list<Entry>::iterator> index_;
  std::atomic<std::uint64_t> inval_seq_{0};
  std::array<std::uint64_t, kSlots> slot_seq_{};  // guarded by mu_
  Stats stats_;                                   // guarded by mu_
};

}  // namespace graphion
