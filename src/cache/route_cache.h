#pragma once
// Tier-1 cache: (src, dst) -> computed route, invalidated by a global epoch (as in the Go v1).
//
// v1 kept every route forever in a map keyed by (src, dst, epoch): after an epoch bump the old keys
// were unreachable but never freed (unbounded memory growth). Here:
//   * each entry stores the epoch it was computed at; a lookup that finds an older epoch treats it as
//     a miss AND deletes it (lazy invalidation: an epoch bump is O(1), cleanup is amortised);
//   * capacity is bounded; when full, the CLOCK algorithm picks a victim: a "hand" sweeps the slots,
//     clearing each slot's referenced bit and evicting the first slot found already clear. CLOCK
//     approximates LRU, but a hit only sets a bit instead of moving a list node.
// The epoch is bumped by every road update, so one update discards every cached route (v1 semantics;
// smarter scoped invalidation was considered and left out of scope).

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace graphion {

struct RouteResult {
  bool found = false;
  std::uint32_t cost_ms = 0;
  std::uint32_t length_m = 0;
  std::vector<std::uint32_t> path;  // node ids, src .. dst
  std::uint32_t settled = 0;        // nodes settled by the search that produced it
  std::uint64_t epoch = 0;          // graph epoch when the search started
};

class RouteCache {
 public:
  struct Stats {
    std::uint64_t hits = 0, misses = 0, stale = 0, inserts = 0, evictions = 0, dropped_stale_puts = 0;
    std::size_t size = 0, capacity = 0;
  };
  using Value = std::shared_ptr<const RouteResult>;

  explicit RouteCache(std::size_t capacity = 65536);

  std::uint64_t epoch() const noexcept { return epoch_.load(std::memory_order_acquire); }
  std::uint64_t bump_epoch() noexcept { return epoch_.fetch_add(1, std::memory_order_acq_rel) + 1; }
  // Stage 8: the route epoch follows the changelog (applied_seq). Monotonic: never moves backwards.
  void advance_epoch(std::uint64_t e) noexcept {
    std::uint64_t cur = epoch_.load(std::memory_order_acquire);
    while (cur < e && !epoch_.compare_exchange_weak(cur, e, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
  }

  Value get(std::uint32_t src, std::uint32_t dst);  // nullptr on miss or stale
  void put(std::uint32_t src, std::uint32_t dst, Value v);  // ignored if v->epoch is already outdated
  void clear();
  Stats stats() const;

 private:
  static std::uint64_t key(std::uint32_t s, std::uint32_t d) { return (std::uint64_t{s} << 32) | d; }
  struct Slot {
    std::uint64_t key = 0;
    Value value;
    bool used = false;
    bool referenced = false;
  };
  void free_slot(std::size_t i);  // caller holds mu_

  const std::size_t capacity_;
  std::atomic<std::uint64_t> epoch_{0};
  mutable std::mutex mu_;
  std::vector<Slot> slots_;
  std::unordered_map<std::uint64_t, std::size_t> index_;
  std::vector<std::size_t> free_;
  std::size_t hand_ = 0;
  Stats stats_;
};

}  // namespace graphion
