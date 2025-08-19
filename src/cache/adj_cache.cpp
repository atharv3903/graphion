#include "cache/adj_cache.h"

namespace graphion {

AdjCache::AdjCache(std::size_t capacity, bool epoch_checked_fills)
    : capacity_(capacity == 0 ? 1 : capacity), checked_(epoch_checked_fills) {
  index_.reserve(capacity_ * 2);
}

AdjCache::Value AdjCache::get(std::uint32_t node) {
  std::lock_guard lk(mu_);
  auto it = index_.find(node);
  if (it == index_.end()) {
    ++stats_.misses;
    return nullptr;
  }
  ++stats_.hits;
  lru_.splice(lru_.begin(), lru_, it->second);  // move to front: O(1), iterators stay valid
  return it->second->second;
}

bool AdjCache::insert(std::uint32_t node, Value v, std::uint64_t ticket) {
  Value evicted;  // destroyed after the lock is released
  std::lock_guard lk(mu_);
  if (checked_ && slot_seq_[node % kSlots] > ticket) {
    ++stats_.stale_rejects;
    return false;
  }
  auto it = index_.find(node);
  if (it != index_.end()) {  // another thread filled it first: keep the newer value, refresh position
    it->second->second = std::move(v);
    lru_.splice(lru_.begin(), lru_, it->second);
    return true;
  }
  lru_.emplace_front(node, std::move(v));
  index_.emplace(node, lru_.begin());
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

void AdjCache::invalidate(std::uint32_t node) {
  std::lock_guard lk(mu_);
  const std::uint64_t seq = inval_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
  slot_seq_[node % kSlots] = seq;
  ++stats_.invalidations;
  auto it = index_.find(node);
  if (it != index_.end()) {
    lru_.erase(it->second);
    index_.erase(it);
  }
}

void AdjCache::clear() {
  std::lock_guard lk(mu_);
  lru_.clear();
  index_.clear();
}

AdjCache::Stats AdjCache::stats() const {
  std::lock_guard lk(mu_);
  Stats s = stats_;
  s.size = lru_.size();
  s.capacity = capacity_;
  return s;
}

}  // namespace graphion
