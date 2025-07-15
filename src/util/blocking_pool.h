#pragma once
// BlockingPool<T>: a fixed-capacity pool of expensive, non-thread-safe objects (e.g. DB connections).
//
// Guarantees
//   * At most `capacity` objects exist at any time (idle + leased).
//   * An object is used by at most one thread at a time: acquire() hands out exclusive ownership
//     through a Lease, and the object returns to the pool when the Lease is destroyed (RAII).
//   * Objects are created lazily, and the (slow) factory runs WITHOUT holding the pool lock,
//     so one thread opening a connection does not block threads returning connections.
//   * A returned object that fails the `reusable` predicate (e.g. a connection that saw
//     "server gone away") is destroyed instead of returned, freeing its slot for a fresh one.
//
// Lifetime rule: the pool must outlive every Lease it hands out.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace graphion {

struct PoolStats {
  std::uint64_t acquires = 0;   // successful acquires
  std::uint64_t waits = 0;      // acquires that had to block at least once
  std::uint64_t timeouts = 0;   // acquires that gave up
  std::uint64_t created = 0;    // objects constructed by the factory
  std::uint64_t discarded = 0;  // objects destroyed because they were not reusable
  std::size_t idle = 0;
  std::size_t total = 0;        // idle + leased (+ being created)
  std::size_t capacity = 0;
};

template <class T>
class BlockingPool {
 public:
  using Factory = std::function<std::unique_ptr<T>()>;
  using Reusable = std::function<bool(const T&)>;

  class Lease {
   public:
    Lease() = default;
    Lease(Lease&& o) noexcept : pool_(std::exchange(o.pool_, nullptr)), item_(std::move(o.item_)) {}
    Lease& operator=(Lease&& o) noexcept {
      if (this != &o) {
        release();
        pool_ = std::exchange(o.pool_, nullptr);
        item_ = std::move(o.item_);
      }
      return *this;
    }
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    ~Lease() { release(); }

    T* get() const noexcept { return item_.get(); }
    T* operator->() const noexcept { return item_.get(); }
    T& operator*() const noexcept { return *item_; }
    explicit operator bool() const noexcept { return item_ != nullptr; }

    // Destroy the object instead of returning it (caller knows it is broken).
    void discard() noexcept {
      if (pool_) {
        pool_->give_back(std::move(item_), /*force_discard=*/true);
        pool_ = nullptr;
      }
    }

   private:
    friend class BlockingPool;
    Lease(BlockingPool* p, std::unique_ptr<T> it) : pool_(p), item_(std::move(it)) {}
    void release() noexcept {
      if (pool_) {
        pool_->give_back(std::move(item_), /*force_discard=*/false);
        pool_ = nullptr;
      }
    }
    BlockingPool* pool_ = nullptr;
    std::unique_ptr<T> item_;
  };

  BlockingPool(std::size_t capacity, Factory factory, Reusable reusable = {})
      : capacity_(capacity), factory_(std::move(factory)), reusable_(std::move(reusable)) {
    idle_.reserve(capacity_);
  }
  BlockingPool(const BlockingPool&) = delete;
  BlockingPool& operator=(const BlockingPool&) = delete;
  ~BlockingPool() = default;  // all leases must already be returned (see lifetime rule)

  // Returns an exclusive Lease, or std::nullopt if none became available within `timeout`.
  // Exceptions thrown by the factory propagate to the caller (and the reserved slot is released).
  std::optional<Lease> acquire(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock lk(mu_);
    bool waited = false;
    for (;;) {
      if (!idle_.empty()) {  // fast path: reuse an idle object (LIFO keeps hot connections hot)
        std::unique_ptr<T> it = std::move(idle_.back());
        idle_.pop_back();
        ++stats_.acquires;
        if (waited) ++stats_.waits;
        return Lease(this, std::move(it));
      }
      if (total_ < capacity_) {  // reserve a slot, then build outside the lock
        ++total_;
        lk.unlock();
        std::unique_ptr<T> it;
        try {
          it = factory_();
        } catch (...) {
          lk.lock();
          --total_;
          cv_.notify_one();  // someone waiting may now try to create
          throw;
        }
        lk.lock();
        ++stats_.created;
        ++stats_.acquires;
        if (waited) ++stats_.waits;
        return Lease(this, std::move(it));
      }
      // Pool exhausted: wait. wait_until handles spurious wakeups via the loop.
      waited = true;
      if (cv_.wait_until(lk, deadline) == std::cv_status::timeout) {
        // One last check: an object may have been returned exactly at the deadline.
        if (idle_.empty() && total_ >= capacity_) {
          ++stats_.timeouts;
          return std::nullopt;
        }
      }
    }
  }

  PoolStats stats() const {
    std::lock_guard lk(mu_);
    PoolStats s = stats_;
    s.idle = idle_.size();
    s.total = total_;
    s.capacity = capacity_;
    return s;
  }

  std::size_t capacity() const noexcept { return capacity_; }

 private:
  void give_back(std::unique_ptr<T> it, bool force_discard) noexcept {
    if (!it) return;
    // Evaluate the predicate outside the lock: it may touch the object (cheap, but no need to serialise).
    const bool keep = !force_discard && (!reusable_ || reusable_(*it));
    if (!keep) {
      it.reset();  // destroy outside the lock (closing a socket can be slow)
      std::lock_guard lk(mu_);
      --total_;
      ++stats_.discarded;
    } else {
      std::lock_guard lk(mu_);
      idle_.push_back(std::move(it));
    }
    cv_.notify_one();
  }

  const std::size_t capacity_;
  Factory factory_;
  Reusable reusable_;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::vector<std::unique_ptr<T>> idle_;
  std::size_t total_ = 0;
  PoolStats stats_;
};

}  // namespace graphion
