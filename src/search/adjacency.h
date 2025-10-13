#pragma once
// Where a search gets a node's outgoing edges from.
//   CachingAdjacency  per-node cache (AdjCache) in front of a node loader     --adj-granularity=node  (v1)
//   BlockAdjacency    block cache (BlockCache) in front of a block loader     --adj-granularity=block (stage 5)
//   CsrAdjacency      the in-memory CsrGraph                                   tests, oracle comparisons
//
// Both caching sources do exactly one cache lookup per call (one per settled node). A miss goes
// through UnitCache::fill: ticket before the load, epoch-checked insert (#2), and with ShardedLru
// (stage 6) possibly a wait on another thread's in-flight load instead of a DB query. Both work
// with either cache implementation (global CheckedLru, ShardedLru).

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "cache/adj_cache.h"
#include "cache/block.h"
#include "cache/checked_lru.h"
#include "cache/unit_cache.h"
#include "graph/csr_graph.h"
#include "store/graph_store.h"

namespace graphion {

using BlockCache = CheckedLru<Block>;

// A node's out-edges plus whatever keeps them alive while the caller iterates (the per-node list or
// the whole block). Copying the owner is one atomic reference-count increment (stage 7 removes it).
struct Neighbors {
  std::span<const AdjEdge> edges;
  std::shared_ptr<const void> owner;
};

class AdjacencySource {
 public:
  virtual ~AdjacencySource() = default;
  virtual Neighbors neighbors(std::uint32_t node) = 0;
};

// What one request did (per-request object, single thread).
struct AdjacencyCounters {
  std::uint32_t lookups = 0;         // neighbors() calls
  std::uint32_t hits = 0, misses = 0;  // misses = DB queries
  std::uint32_t rejected_fills = 0;  // fills refused by the epoch check
  std::uint32_t coalesced = 0;       // misses served by another thread's in-flight load (no DB query)
  std::uint32_t units_touched = 0;   // distinct cache units (nodes or blocks) this request needed
  double load_us = 0;                // time spent in the loader (DB round trips)
};

// Counts distinct ids seen by one request.
class TouchSet {
 public:
  bool touch(std::uint32_t id) {
    if (id >= seen_.size()) seen_.resize(std::size_t{id} + 1 + seen_.size() / 2, false);
    if (seen_[id]) return false;
    seen_[id] = true;
    return true;
  }

 private:
  std::vector<bool> seen_;
};

class CachingAdjacency final : public AdjacencySource {
 public:
  using Loader = std::function<AdjList(std::uint32_t node)>;
  CachingAdjacency(UnitCache<AdjList>& cache, Loader load) : cache_(cache), load_(std::move(load)) {}

  Neighbors neighbors(std::uint32_t node) override;

  // Test hook: runs after the load and before the cache insert (to reproduce the stale-fill race).
  std::function<void(std::uint32_t node)> after_load_hook;
  AdjacencyCounters counters;

 private:
  UnitCache<AdjList>& cache_;
  Loader load_;
  TouchSet touched_;
};

class BlockAdjacency final : public AdjacencySource {
 public:
  using Loader = std::function<std::shared_ptr<const Block>(std::uint32_t block_id)>;
  BlockAdjacency(UnitCache<Block>& cache, Loader load, std::uint32_t block_shift)
      : cache_(cache), load_(std::move(load)), shift_(block_shift) {}

  Neighbors neighbors(std::uint32_t node) override;

  // Test hook: runs after the load and before the cache insert; argument = block id.
  std::function<void(std::uint32_t block)> after_load_hook;
  AdjacencyCounters counters;

 private:
  UnitCache<Block>& cache_;
  Loader load_;
  std::uint32_t shift_;
  TouchSet touched_;
};

class CsrAdjacency final : public AdjacencySource {
 public:
  explicit CsrAdjacency(const CsrGraph& g);
  Neighbors neighbors(std::uint32_t node) override { return {*lists_[node], lists_[node]}; }

 private:
  std::vector<AdjCache::Value> lists_;
};

}  // namespace graphion
