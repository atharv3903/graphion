#include "cache/qsbr.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace graphion {

namespace {
std::atomic<std::uint64_t> g_next_domain_id{1};

// Per thread: which record this thread owns in each domain it has used. Domain ids are never
// reused, so an entry left behind by a destroyed domain can never be mistaken for a live one.
struct Registration {
  std::uint64_t domain;
  void* rec;
};
thread_local std::vector<Registration> tl_regs;
}  // namespace

QsbrDomain::QsbrDomain(std::size_t max_threads)
    : id_(g_next_domain_id.fetch_add(1, std::memory_order_relaxed)),
      max_threads_(max_threads == 0 ? 1 : max_threads),
      recs_(new ThreadRec[max_threads_]) {}

QsbrDomain::~QsbrDomain() {
  for (auto& r : retired_) r.del(r.p);
}

QsbrDomain::ThreadRec& QsbrDomain::self() {
  for (const auto& r : tl_regs)
    if (r.domain == id_) return *static_cast<ThreadRec*>(r.rec);
  const std::size_t i = used_.fetch_add(1, std::memory_order_relaxed);
  if (i >= max_threads_) throw std::runtime_error("QsbrDomain: more threads than max_threads");
  tl_regs.push_back({id_, &recs_[i]});
  return recs_[i];
}

void QsbrDomain::online() {
  ThreadRec& r = self();
  r.local.store(epoch_.load(std::memory_order_acquire), std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_seq_cst);  // the store above before any slot load (see header)
}

void QsbrDomain::quiescent() {
  ThreadRec& r = self();
  r.local.store(epoch_.load(std::memory_order_acquire), std::memory_order_release);  // earlier loads done first
  std::atomic_thread_fence(std::memory_order_seq_cst);  // and before any later slot load (as in online)
  if (retired_count_.load(std::memory_order_relaxed) != 0) reclaim();
}

void QsbrDomain::offline() {
  self().local.store(kOffline, std::memory_order_release);  // all my slot loads happen before this
  if (retired_count_.load(std::memory_order_relaxed) != 0) reclaim();
}

bool QsbrDomain::is_online() const {
  for (const auto& r : tl_regs)
    if (r.domain == id_) return static_cast<const ThreadRec*>(r.rec)->local.load(std::memory_order_relaxed) != kOffline;
  return false;
}

void QsbrDomain::retire(const void* p, Deleter del, std::size_t bytes) {
  if (!p) return;
  std::atomic_thread_fence(std::memory_order_seq_cst);  // the unlink before the epoch bump (see header)
  std::lock_guard lk(mu_);
  const std::uint64_t e = epoch_.fetch_add(1, std::memory_order_seq_cst);
  retired_.push_back({p, del, bytes, e});
  retired_count_.fetch_add(1, std::memory_order_relaxed);
  const std::size_t now = retired_bytes_.fetch_add(bytes, std::memory_order_relaxed) + bytes;
  ++retired_total_;
  max_retired_bytes_ = std::max(max_retired_bytes_, now);
}

std::size_t QsbrDomain::reclaim() {
  std::vector<Retired> to_free;
  {
    std::unique_lock lk(mu_, std::try_to_lock);  // someone else is reclaiming: let them
    if (!lk.owns_lock() || retired_.empty()) return 0;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    std::uint64_t min_online = kOffline;
    const std::size_t n = std::min(used_.load(std::memory_order_acquire), max_threads_);
    for (std::size_t i = 0; i < n; ++i) min_online = std::min(min_online, recs_[i].local.load(std::memory_order_acquire));
    // Retired at epoch e is safe once every online thread has local > e.
    std::size_t k = 0;
    while (k < retired_.size() && retired_[k].epoch < min_online) ++k;
    if (k == 0) return 0;
    to_free.assign(retired_.begin(), retired_.begin() + static_cast<std::ptrdiff_t>(k));
    retired_.erase(retired_.begin(), retired_.begin() + static_cast<std::ptrdiff_t>(k));
    std::size_t bytes = 0;
    for (const auto& r : to_free) bytes += r.bytes;
    retired_count_.fetch_sub(k, std::memory_order_relaxed);
    retired_bytes_.fetch_sub(bytes, std::memory_order_relaxed);
    freed_total_ += k;
  }
  for (const auto& r : to_free) r.del(r.p);  // outside the lock
  return to_free.size();
}

QsbrDomain::Stats QsbrDomain::stats() const {
  std::lock_guard lk(mu_);
  Stats s;
  s.epoch = epoch_.load(std::memory_order_relaxed);
  s.retired_total = retired_total_;
  s.freed_total = freed_total_;
  s.retired_now = retired_.size();
  s.retired_bytes_now = retired_bytes_.load(std::memory_order_relaxed);
  s.max_retired_bytes = max_retired_bytes_;
  s.threads_registered = std::min(used_.load(std::memory_order_relaxed), max_threads_);
  return s;
}

}  // namespace graphion
