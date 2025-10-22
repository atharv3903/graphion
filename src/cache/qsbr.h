#pragma once
// QsbrDomain (stage 7, scope item #5): quiescent-state-based reclamation for the tier-2 cache.
//
// Problem. With raw-pointer lookups a search holds `const Block*` across thousands of neighbour
// scans. If the block is evicted or invalidated meanwhile, freeing it at once is a use-after-free.
// Stages 3-6 solved this with shared_ptr: every lookup writes the block's reference count, and on a
// hot block every core writes the same cache line (stage 6 measured the resulting flat scaling).
//
// Idea (the RCU family). A reader announces when it may hold pointers, but never per pointer:
//   online()   at the start of a request: record the current global epoch E in my slot
//   offline()  at the end of a request: record "offline" (I hold nothing)
// A writer that unlinks a block does not free it; it RETIRES it with retire epoch r = E, then E++.
// The block is freed once every thread is either offline or online with an epoch > r: such a
// thread went online after the unlink, so it cannot have found the block.
//
// Cost on the read path: zero per lookup; one store + one fence at online(), one store at offline()
// (per request, ~5,800 lookups). A thread that stays online forever blocks reclamation (the
// classic QSBR liveness rule); the server's requests are bounded, and the retire list is bounded
// by the cache (it stops evicting when the list is over its byte budget; see qsbr_cache.h).
//
// Memory ordering (why it is safe):
//   reader: local.store(E_read); fence(seq_cst); ... slot.load(acquire) ...; local.store(OFFLINE, release)
//   writer: slot.store(nullptr); fence(seq_cst); r = E.fetch_add(1); later: fence; read every local
// The two seq_cst fences are totally ordered. If the writer's fence comes first, the reader's later
// slot load sees the unlink (cannot obtain the block). If the reader's fence comes first, the
// writer's scan sees the reader's epoch (<= r) and keeps the block. Either way no use-after-free.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace graphion {

class QsbrDomain {
 public:
  static constexpr std::uint64_t kOffline = ~std::uint64_t{0};
  using Deleter = void (*)(const void*);

  struct Stats {
    std::uint64_t epoch = 0;
    std::uint64_t retired_total = 0, freed_total = 0;
    std::size_t retired_now = 0, retired_bytes_now = 0, max_retired_bytes = 0;
    std::size_t threads_registered = 0;
  };

  explicit QsbrDomain(std::size_t max_threads = 1024);
  ~QsbrDomain();  // frees everything still retired: no thread may be online
  QsbrDomain(const QsbrDomain&) = delete;
  QsbrDomain& operator=(const QsbrDomain&) = delete;

  // Read side (per calling thread). Not reentrant: one online section at a time per thread.
  void online();
  void offline();  // also tries to reclaim if anything is retired
  bool is_online() const;
  // Quiescent point INSIDE an online section: "I hold no pointers obtained before this call".
  // Refreshes my epoch, so values retired earlier can be freed without waiting for the request to
  // end. Dijkstra holds no cache pointer between two neighbour expansions, so the QSBR adjacency
  // source calls this every N lookups: grace periods shrink from one request (~2 s for a thrashing
  // route) to N lookups (stage 7, P4). Also reclaims opportunistically.
  void quiescent();

  // `p` must already be unlinked (no new reader can find it). Freed with `del` after a grace period.
  void retire(const void* p, Deleter del, std::size_t bytes);
  std::size_t retired_bytes() const noexcept { return retired_bytes_.load(std::memory_order_relaxed); }

  // Frees every retired object whose grace period has passed. Returns how many were freed.
  std::size_t reclaim();
  Stats stats() const;

  class Guard {  // RAII online section
   public:
    explicit Guard(QsbrDomain& d) : d_(d) { d_.online(); }
    ~Guard() { d_.offline(); }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;

   private:
    QsbrDomain& d_;
  };

 private:
  struct alignas(64) ThreadRec {  // one cache line per thread: no false sharing between readers
    std::atomic<std::uint64_t> local{kOffline};
  };
  struct Retired {
    const void* p;
    Deleter del;
    std::size_t bytes;
    std::uint64_t epoch;
  };

  ThreadRec& self();

  const std::uint64_t id_;  // unique per domain (thread-local registrations are keyed by it)
  const std::size_t max_threads_;
  std::unique_ptr<ThreadRec[]> recs_;
  std::atomic<std::size_t> used_{0};
  alignas(64) std::atomic<std::uint64_t> epoch_{1};
  alignas(64) mutable std::mutex mu_;  // retire list
  std::vector<Retired> retired_;       // in increasing epoch order
  std::atomic<std::size_t> retired_count_{0};
  std::atomic<std::size_t> retired_bytes_{0};
  std::uint64_t retired_total_ = 0, freed_total_ = 0;  // guarded by mu_
  std::size_t max_retired_bytes_ = 0;                  // guarded by mu_
};

}  // namespace graphion
