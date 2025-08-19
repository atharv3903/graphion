#pragma once
// Tier-2 cache: node -> outgoing edges, LRU, fixed capacity (default 2,048 entries, as on the resume).
//
// Stage 3 deliberately mirrors the Go v1 design (one mutex, one entry per node) so later stages can
// be measured against it: blocks (stage 5), sharding (stage 6), lock-free reads (stage 7).
//
// Values are immutable `shared_ptr<const AdjList>`: a reader keeps its pointer even if the entry is
// evicted or invalidated meanwhile, so no reader ever sees freed memory.
//
// ---- The stale-fill race (scope item #2) and its fix ------------------------------------------
// Race in v1:  reader R misses node u and reads u's edges from MySQL (old values)
//              writer W commits an update to u's edge, then invalidates u (nothing cached yet)
//              R inserts the OLD edges  ->  stale forever (until evicted)
// Fix ("epoch-checked fill"): R takes a ticket = current invalidation sequence number BEFORE its DB
// read. invalidate(u) increments the sequence and records it in a slot for u. R's insert is rejected
// if u's slot holds a sequence newer than R's ticket. Argument: W invalidates only after its commit;
// if R's read missed W's commit, R's read started before the commit, hence before the invalidation,
// hence R's ticket is older than the invalidation's sequence -> rejected. If R's read saw the commit,
// accepting it is correct (and rejecting it would merely cost one extra DB read later).
// Slots are striped (node mod 1024) to keep memory constant: a collision can only cause a needless
// rejection, never a stale accept.

#include <array>
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "store/graph_store.h"

namespace graphion {

class AdjCache {
 public:
  struct Stats {
    std::uint64_t hits = 0, misses = 0, inserts = 0, evictions = 0, invalidations = 0, stale_rejects = 0;
    std::size_t size = 0, capacity = 0;
  };
  using Value = std::shared_ptr<const AdjList>;

  explicit AdjCache(std::size_t capacity = 2048, bool epoch_checked_fills = true);

  Value get(std::uint32_t node);             // nullptr on miss; counts hit/miss; refreshes LRU position
  std::uint64_t fill_ticket() const noexcept { return inval_seq_.load(std::memory_order_acquire); }
  bool insert(std::uint32_t node, Value v, std::uint64_t ticket);  // false = rejected as possibly stale
  void invalidate(std::uint32_t node);       // call AFTER the DB change committed
  void clear();
  Stats stats() const;
  std::size_t capacity() const noexcept { return capacity_; }

 private:
  static constexpr std::size_t kSlots = 1024;
  using Entry = std::pair<std::uint32_t, Value>;

  const std::size_t capacity_;
  const bool checked_;
  mutable std::mutex mu_;
  std::list<Entry> lru_;  // front = most recently used
  std::unordered_map<std::uint32_t, std::list<Entry>::iterator> index_;
  std::atomic<std::uint64_t> inval_seq_{0};
  std::array<std::uint64_t, kSlots> slot_seq_{};  // guarded by mu_
  Stats stats_;                                   // guarded by mu_
};

}  // namespace graphion
