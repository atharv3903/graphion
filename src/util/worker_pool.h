#pragma once
// WorkerPool: fixed set of threads consuming a bounded FIFO queue of tasks.
//
// Why it exists: Drogon's event-loop threads multiplex many connections each. Any blocking work
// (a DB round trip now; Dijkstra + cache misses from stage 3) must not run on them, or every
// connection on that loop stalls. Handlers hand blocking work to this pool and respond from it.
//
// Bounded queue: try_submit() fails fast when the queue is full instead of letting work pile up
// without limit; the HTTP layer turns that into 503. (Full overload control is out of scope.)

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace graphion {

class WorkerPool {
 public:
  using Task = std::function<void()>;
  using ThreadHook = std::function<void(std::size_t worker_index)>;

  struct Stats {
    std::uint64_t submitted = 0;
    std::uint64_t rejected = 0;
    std::uint64_t completed = 0;
    std::uint64_t failed = 0;  // tasks that threw
    std::size_t queued = 0;
    std::size_t threads = 0;
    std::size_t capacity = 0;
  };

  // on_start runs once on each worker thread before it takes tasks (e.g. per-thread library init).
  WorkerPool(std::size_t threads, std::size_t queue_capacity, ThreadHook on_start = {});
  ~WorkerPool();
  WorkerPool(const WorkerPool&) = delete;
  WorkerPool& operator=(const WorkerPool&) = delete;

  bool try_submit(Task task);  // false if the queue is full or the pool is shutting down
  void shutdown();             // stop accepting, finish queued tasks, join threads (idempotent)
  Stats stats() const;

 private:
  void run(std::size_t index);

  const std::size_t capacity_;
  const std::size_t nthreads_;
  ThreadHook on_start_;
  std::mutex join_mu_;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Task> queue_;
  bool stopping_ = false;
  std::vector<std::thread> threads_;
  std::uint64_t submitted_ = 0, rejected_ = 0;
  std::atomic<std::uint64_t> completed_{0}, failed_{0};
};

}  // namespace graphion
