#include "cache/route_cache.h"

namespace graphion {

RouteCache::RouteCache(std::size_t capacity) : capacity_(capacity == 0 ? 1 : capacity), slots_(capacity_) {
  index_.reserve(capacity_ * 2);
  free_.reserve(capacity_);
  for (std::size_t i = capacity_; i-- > 0;) free_.push_back(i);  // pop_back yields slot 0 first
}

void RouteCache::free_slot(std::size_t i) {
  index_.erase(slots_[i].key);
  slots_[i] = Slot{};
  free_.push_back(i);
}

RouteCache::Value RouteCache::get(std::uint32_t src, std::uint32_t dst) {
  Value stale_value;  // released after unlocking
  std::lock_guard lk(mu_);
  auto it = index_.find(key(src, dst));
  if (it == index_.end()) {
    ++stats_.misses;
    return nullptr;
  }
  Slot& s = slots_[it->second];
  if (s.value->epoch != epoch()) {  // computed before the latest road update: unusable
    ++stats_.stale;
    stale_value = std::move(s.value);
    free_slot(it->second);
    return nullptr;
  }
  ++stats_.hits;
  s.referenced = true;
  return s.value;
}

void RouteCache::put(std::uint32_t src, std::uint32_t dst, Value v) {
  Value victim_value;
  std::lock_guard lk(mu_);
  if (v->epoch != epoch()) {  // the graph changed while this route was being computed
    ++stats_.dropped_stale_puts;
    return;
  }
  const auto k = key(src, dst);
  if (auto it = index_.find(k); it != index_.end()) {
    slots_[it->second].value = std::move(v);
    slots_[it->second].referenced = true;
    return;
  }
  std::size_t i;
  if (!free_.empty()) {
    i = free_.back();
    free_.pop_back();
  } else {
    // CLOCK: give referenced slots a second chance; evict the first unreferenced one.
    for (;;) {
      Slot& s = slots_[hand_];
      const std::size_t cur = hand_;
      hand_ = (hand_ + 1) % capacity_;
      if (s.referenced) {
        s.referenced = false;
        continue;
      }
      victim_value = std::move(s.value);
      index_.erase(s.key);
      i = cur;
      ++stats_.evictions;
      break;
    }
  }
  slots_[i] = Slot{k, std::move(v), true, false};
  index_.emplace(k, i);
  ++stats_.inserts;
}

void RouteCache::clear() {
  std::lock_guard lk(mu_);
  for (std::size_t i = 0; i < capacity_; ++i) {
    if (slots_[i].used) free_slot(i);
  }
}

RouteCache::Stats RouteCache::stats() const {
  std::lock_guard lk(mu_);
  Stats s = stats_;
  s.size = index_.size();
  s.capacity = capacity_;
  return s;
}

}  // namespace graphion
