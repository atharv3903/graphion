#pragma once
// QsbrCache<V> (stage 7, scope item #5): tier-2 cache whose hits write NOTHING shared.
//
//   get(key):  slots[key].load(acquire)  -> raw pointer (or null)     no lock, no reference count
//              + set the slot's CLOCK reference bit only if it is clear (a write at most once per
//                sweep of the clock hand; a warm, non-evicting cache sees zero writes)
//
// Why a table: block ids (and node ids) are dense, 0..n-1, so the index is an array of atomic
// pointers instead of a hash map that would need a lock to read safely. Memory: 16 bytes per key
// (91 blocks: 1.5 KB; per-node granularity: 11,595 keys = 185 KB), independent of capacity.
//
// Misses, fills, evictions and invalidations take ONE writer mutex (they are slow paths: a miss is a
// ~0.2 ms MySQL query). They keep everything stage 6 had: miss coalescing (one load per key, errors
// to every waiter), detaching in-flight loads on invalidation, and epoch-checked fills (#2).
//
// Eviction is CLOCK (second chance): a hand sweeps the table; a slot whose reference bit is set gets
// it cleared and is skipped, the first unreferenced occupied slot is evicted. Evicted and replaced
// values are not freed but RETIRED to the QsbrDomain; readers hold raw pointers only between
// QsbrDomain::online() and offline() (one request).
//
// Bounded retired memory: if the domain's retired bytes exceed `retire_budget_bytes`, a fill that
// would need an eviction does not insert (the cache stops churning until readers go offline and the
// list drains). A value that nobody else ever saw (not inserted, no coalesced waiters) is returned
// as PRIVATE: the requester frees it at the end of its request without any grace period.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "cache/qsbr.h"
#include "cache/unit_cache.h"

namespace graphion {

struct QsbrCacheOptions {
  std::size_t keys = 0;          // key space 0..keys-1 (blocks or nodes of the graph)
  std::size_t capacity = 2048;   // max occupied slots (clamped to keys)
  bool coalesce_misses = true;
  bool epoch_checked_fills = true;
  std::size_t retire_budget_bytes = 64u << 20;
};

// How to free and size a value: specialised for Block and AdjList where they are defined.
template <class V>
struct QsbrTraits;

template <class V>
class QsbrCache {
 public:
  struct Fill {
    const V* value = nullptr;  // valid until the caller's offline()
    bool loaded = false, waited = false, rejected = false;
    bool private_value = false;  // caller owns it: free with QsbrTraits<V>::destroy after use
  };

  QsbrCache(QsbrDomain& domain, QsbrCacheOptions o) : dom_(domain), opt_(o) {
    if (opt_.keys == 0) throw std::invalid_argument("QsbrCache: key space must be > 0");
    if (opt_.capacity == 0) opt_.capacity = 1;
    if (opt_.capacity > opt_.keys) opt_.capacity = opt_.keys;
    slots_ = std::make_unique<Slot[]>(opt_.keys);
  }
  ~QsbrCache() {  // no reader may be online
    for (std::size_t i = 0; i < opt_.keys; ++i) QsbrTraits<V>::destroy(slots_[i].ptr.load(std::memory_order_relaxed));
  }
  QsbrCache(const QsbrCache&) = delete;
  QsbrCache& operator=(const QsbrCache&) = delete;

  // Caller must be online. nullptr = miss.
  const V* get(std::uint32_t key) noexcept {
    if (key >= opt_.keys) return nullptr;
    Slot& s = slots_[key];
    const V* p = s.ptr.load(std::memory_order_acquire);
    if (p && !s.ref.load(std::memory_order_relaxed)) s.ref.store(1, std::memory_order_relaxed);
    return p;
  }

  // Caller must be online. `load` returns a new value the caller owns until it is handed over.
  Fill fill(std::uint32_t key, const std::function<const V*()>& load, const std::function<void()>& after_load) {
    if (key >= opt_.keys) throw std::out_of_range("QsbrCache: key outside the key space");
    Fill f;
    std::promise<const V*> mine;
    std::shared_future<const V*> theirs;
    std::uint64_t my_id = 0;
    {
      std::lock_guard lk(mu_);
      ++misses_;
      if (const V* p = slots_[key].ptr.load(std::memory_order_acquire)) {  // filled meanwhile
        f.value = p;
        return f;
      }
      if (opt_.coalesce_misses) {
        if (auto in = inflight_.find(key); in != inflight_.end()) {
          theirs = in->second.future;
          ++in->second.waiters;
          ++coalesced_;
        } else {
          my_id = ++next_load_id_;
          inflight_.emplace(key, InFlight{mine.get_future().share(), my_id, 0});
        }
      }
    }
    if (theirs.valid()) {
      f.value = theirs.get();  // the loader retired or inserted it: protected by our online section
      f.waited = true;
      return f;
    }

    const std::uint64_t ticket = inval_seq_.load(std::memory_order_acquire);  // BEFORE the load
    const V* v = nullptr;
    try {
      v = load();
    } catch (...) {
      if (opt_.coalesce_misses) {
        {
          std::lock_guard lk(mu_);
          erase_inflight_if_mine(key, my_id);
        }
        mine.set_exception(std::current_exception());
      }
      throw;
    }
    f.value = v;
    f.loaded = true;
    if (after_load) after_load();
    {
      std::lock_guard lk(mu_);
      ++loads_;
      std::size_t waiters = 0;
      if (opt_.coalesce_misses) {
        if (auto in = inflight_.find(key); in != inflight_.end() && in->second.id == my_id) {
          waiters = in->second.waiters;
          inflight_.erase(in);
        }
        // (if detached by an invalidation, the waiters it had joined before still count: see below)
      }
      const bool stale = opt_.epoch_checked_fills && slot_seq_[key % kStripes] > ticket;
      bool inserted = false;
      if (stale) {
        f.rejected = true;
        ++stale_rejects_;
      } else {
        inserted = insert_locked(key, v);
      }
      if (!inserted) {
        // Shared with coalesced waiters (or possibly, after a detach, with waiters we no longer
        // count) -> must outlive them: retire. Seen by nobody else -> private to this request.
        if (waiters > 0 || detached_with_waiters(my_id)) {
          dom_.retire(v, &erased_destroy, QsbrTraits<V>::bytes(v));
        } else {
          f.private_value = true;
        }
      }
    }
    if (opt_.coalesce_misses) mine.set_value(v);
    return f;
  }

  // Call AFTER the DB change committed. Caller need not be online.
  void invalidate(std::uint32_t key) {
    if (key >= opt_.keys) return;
    std::lock_guard lk(mu_);
    const std::uint64_t seq = inval_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
    slot_seq_[key % kStripes] = seq;
    ++invalidations_;
    if (auto in = inflight_.find(key); in != inflight_.end()) {  // later misses must not join it
      if (in->second.waiters > 0) detached_with_waiters_.push_back(in->second.id);
      inflight_.erase(in);
    }
    if (const V* old = slots_[key].ptr.exchange(nullptr, std::memory_order_acq_rel)) {
      --occupied_;
      dom_.retire(old, &erased_destroy, QsbrTraits<V>::bytes(old));
    }
  }

  void clear() {
    std::lock_guard lk(mu_);
    for (std::size_t i = 0; i < opt_.keys; ++i)
      if (const V* old = slots_[i].ptr.exchange(nullptr, std::memory_order_acq_rel))
        dom_.retire(old, &erased_destroy, QsbrTraits<V>::bytes(old));
    occupied_ = 0;
  }

  CacheStats stats() const {
    std::lock_guard lk(mu_);
    CacheStats s;
    s.misses = misses_;
    s.inserts = inserts_;
    s.evictions = evictions_;
    s.invalidations = invalidations_;
    s.stale_rejects = stale_rejects_;
    s.loads = loads_;
    s.coalesced = coalesced_;
    s.promotions = 0;
    s.size = occupied_;
    s.capacity = opt_.capacity;
    return s;
  }
  std::uint64_t budget_bypasses() const {
    std::lock_guard lk(mu_);
    return bypasses_;
  }
  std::size_t capacity() const noexcept { return opt_.capacity; }
  QsbrDomain& domain() noexcept { return dom_; }

  static void erased_destroy(const void* p) { QsbrTraits<V>::destroy(static_cast<const V*>(p)); }

 private:
  static constexpr std::size_t kStripes = 1024;
  struct Slot {
    std::atomic<const V*> ptr{nullptr};
    std::atomic<std::uint8_t> ref{0};
  };
  struct InFlight {
    std::shared_future<const V*> future;
    std::uint64_t id;
    std::size_t waiters;
  };

  // Under mu_. Returns false if not inserted (retire budget exhausted and an eviction was needed).
  bool insert_locked(std::uint32_t key, const V* v) {
    Slot& s = slots_[key];
    if (const V* old = s.ptr.load(std::memory_order_relaxed)) {  // a racing fill (no coalescing) won first
      s.ptr.store(v, std::memory_order_release);
      s.ref.store(1, std::memory_order_relaxed);
      dom_.retire(old, &erased_destroy, QsbrTraits<V>::bytes(old));
      return true;
    }
    if (occupied_ >= opt_.capacity) {
      if (dom_.retired_bytes() > opt_.retire_budget_bytes) {
        ++bypasses_;
        return false;
      }
      evict_one_locked();
    }
    s.ref.store(1, std::memory_order_relaxed);
    s.ptr.store(v, std::memory_order_release);  // publish: readers that see the pointer see the block
    ++occupied_;
    ++inserts_;
    return true;
  }

  void evict_one_locked() {
    for (std::size_t step = 0; step < 2 * opt_.keys + 1; ++step) {
      Slot& s = slots_[hand_];
      hand_ = (hand_ + 1) % opt_.keys;
      const V* p = s.ptr.load(std::memory_order_relaxed);
      if (!p) continue;
      if (s.ref.load(std::memory_order_relaxed)) {
        s.ref.store(0, std::memory_order_relaxed);  // second chance
        continue;
      }
      s.ptr.store(nullptr, std::memory_order_release);  // unlink, then retire (QsbrDomain::retire fences)
      --occupied_;
      ++evictions_;
      dom_.retire(p, &erased_destroy, QsbrTraits<V>::bytes(p));
      return;
    }
  }

  void erase_inflight_if_mine(std::uint32_t key, std::uint64_t id) {
    auto in = inflight_.find(key);
    if (in != inflight_.end() && in->second.id == id) inflight_.erase(in);
  }
  bool detached_with_waiters(std::uint64_t id) {
    for (std::size_t i = 0; i < detached_with_waiters_.size(); ++i)
      if (detached_with_waiters_[i] == id) {
        detached_with_waiters_.erase(detached_with_waiters_.begin() + static_cast<std::ptrdiff_t>(i));
        return true;
      }
    return false;
  }

  QsbrDomain& dom_;
  QsbrCacheOptions opt_;
  std::unique_ptr<Slot[]> slots_;
  std::atomic<std::uint64_t> inval_seq_{0};
  mutable std::mutex mu_;  // everything below
  std::unordered_map<std::uint32_t, InFlight> inflight_;
  std::vector<std::uint64_t> detached_with_waiters_;
  std::vector<std::uint64_t> slot_seq_ = std::vector<std::uint64_t>(kStripes, 0);
  std::size_t occupied_ = 0, hand_ = 0;
  std::uint64_t next_load_id_ = 0, misses_ = 0, inserts_ = 0, evictions_ = 0, invalidations_ = 0, stale_rejects_ = 0,
                loads_ = 0, coalesced_ = 0, bypasses_ = 0;
};

}  // namespace graphion
