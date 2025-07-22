#include "util/worker_pool.h"

#include <cstdio>
#include <exception>

namespace graphion {

WorkerPool::WorkerPool(std::size_t threads, std::size_t queue_capacity, ThreadHook on_start)
    : capacity_(queue_capacity), nthreads_(threads), on_start_(std::move(on_start)) {
  threads_.reserve(threads);
  for (std::size_t i = 0; i < threads; ++i) {
    threads_.emplace_back([this, i] { run(i); });
  }
}

WorkerPool::~WorkerPool() { shutdown(); }

bool WorkerPool::try_submit(Task task) {
  {
    std::lock_guard lk(mu_);
    if (stopping_ || queue_.size() >= capacity_) {
      ++rejected_;
      return false;
    }
    queue_.push_back(std::move(task));
    ++submitted_;
  }
  cv_.notify_one();  // notify after unlocking so the woken thread doesn't immediately block on mu_
  return true;
}

void WorkerPool::shutdown() {
  {
    std::lock_guard lk(mu_);
    stopping_ = true;
  }
  cv_.notify_all();
  // threads_ is never resized after construction, so only joining needs serialising
  // (two concurrent shutdown() calls must not join the same thread twice).
  std::lock_guard jl(join_mu_);
  for (auto& t : threads_) {
    if (t.joinable()) t.join();
  }
}

WorkerPool::Stats WorkerPool::stats() const {
  std::lock_guard lk(mu_);
  Stats s;
  s.submitted = submitted_;
  s.rejected = rejected_;
  s.completed = completed_.load(std::memory_order_relaxed);
  s.failed = failed_.load(std::memory_order_relaxed);
  s.queued = queue_.size();
  s.threads = nthreads_;
  s.capacity = capacity_;
  return s;
}

void WorkerPool::run(std::size_t index) {
  if (on_start_) on_start_(index);
  for (;;) {
    Task task;
    {
      std::unique_lock lk(mu_);
      // Predicate form of wait: correct under spurious wakeups and lost-notification races.
      cv_.wait(lk, [this] { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) return;  // stopping_ and drained: exit
      task = std::move(queue_.front());
      queue_.pop_front();
    }
    try {
      task();
      completed_.fetch_add(1, std::memory_order_relaxed);
    } catch (const std::exception& e) {
      failed_.fetch_add(1, std::memory_order_relaxed);
      std::fprintf(stderr, "[worker %zu] task threw: %s\n", index, e.what());
    } catch (...) {
      failed_.fetch_add(1, std::memory_order_relaxed);
      std::fprintf(stderr, "[worker %zu] task threw a non-std exception\n", index);
    }
  }
}

}  // namespace graphion
