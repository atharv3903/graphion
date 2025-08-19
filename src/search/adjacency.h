#pragma once
// Where a search gets a node's outgoing edges from.
//   CachingAdjacency  AdjCache in front of a loader (MySQL in the server)  — production path
//   CsrAdjacency      the in-memory CsrGraph                                  — tests, oracle comparisons

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "cache/adj_cache.h"
#include "graph/csr_graph.h"
#include "store/graph_store.h"

namespace graphion {

class AdjacencySource {
 public:
  virtual ~AdjacencySource() = default;
  virtual AdjCache::Value neighbors(std::uint32_t node) = 0;
};

// Cache first; on a miss, call `load` (a DB read) and fill the cache with an epoch-checked insert.
// Per-request object: also counts what this one request did.
class CachingAdjacency final : public AdjacencySource {
 public:
  using Loader = std::function<AdjList(std::uint32_t node)>;
  CachingAdjacency(AdjCache& cache, Loader load) : cache_(cache), load_(std::move(load)) {}

  AdjCache::Value neighbors(std::uint32_t node) override;

  // Test hook: runs after the load and before the cache insert (to reproduce the stale-fill race).
  std::function<void(std::uint32_t node)> after_load_hook;

  std::uint32_t hits = 0, misses = 0, rejected_fills = 0;
  double load_us = 0;  // time spent in `load` (DB round trips)

 private:
  AdjCache& cache_;
  Loader load_;
};

class CsrAdjacency final : public AdjacencySource {
 public:
  explicit CsrAdjacency(const CsrGraph& g);
  AdjCache::Value neighbors(std::uint32_t node) override { return lists_[node]; }

 private:
  std::vector<AdjCache::Value> lists_;
};

}  // namespace graphion
