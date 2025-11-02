#pragma once
// Block (scope item #3): the out-edges of 2^shift consecutive node ids (default 128) in CSR form,
// immutable after construction, stored in ONE allocation:
//
//   [ header: id, first_node, node_count, edge_count ][ u32 offsets[node_count + 1] ][ AdjEdge edges[edge_count] ]
//
// Why blocks: node ids are in Hilbert order (stage 2), so 128 consecutive ids are a compact patch of
// the map. Dijkstra's frontier grows outward through space, so one DB query for a block (a single
// range scan of the clustered primary key) brings in the neighbourhood the search is about to
// expand. With per-node entries a search gets no reuse from its own loads (it expands each node
// once); with blocks it reuses every load up to 128 times.
//
// One allocation: a block's neighbour scans touch one contiguous region, and freeing it is one call.
// The shared_ptr control block is a second, small allocation (std::shared_ptr with a deleter);
// stage 7 (QSBR) removes reference counting altogether.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "store/graph_store.h"

namespace graphion {

struct CsrGraph;

constexpr std::uint32_t kDefaultBlockShift = 7;  // 128 nodes per block

class Block {
 public:
  // `rows` must be sorted by src (edge order within a src preserved) with every src in
  // [first_node, first_node + node_count). Throws std::invalid_argument otherwise.
  static std::shared_ptr<const Block> build(std::uint32_t id, std::uint32_t first_node, std::uint32_t node_count,
                                            std::span<const BlockRow> rows);

  // Block `id` of an in-memory graph (tests, tools, oracle comparisons).
  static std::shared_ptr<const Block> from_csr(const CsrGraph& g, std::uint32_t id, std::uint32_t shift);

  // Raw forms (stage 7, QSBR cache): the caller owns the block and frees it with destroy().
  static const Block* build_raw(std::uint32_t id, std::uint32_t first_node, std::uint32_t node_count,
                                std::span<const BlockRow> rows);
  static const Block* from_csr_raw(const CsrGraph& g, std::uint32_t id, std::uint32_t shift);
  static void destroy(const Block* b) noexcept;

  std::uint32_t id() const noexcept { return id_; }
  std::uint32_t first_node() const noexcept { return first_; }
  std::uint32_t node_count() const noexcept { return count_; }
  std::uint32_t edge_count() const noexcept { return edges_n_; }
  bool contains(std::uint32_t node) const noexcept { return node >= first_ && node - first_ < count_; }

  // Out-edges of `node`, which must be in this block (checked in debug builds).
  std::span<const AdjEdge> out(std::uint32_t node) const noexcept;

  // Bytes of the single allocation (header + offsets + edges).
  std::size_t bytes() const noexcept { return alloc_bytes(count_, edges_n_); }
  static std::size_t alloc_bytes(std::uint32_t node_count, std::uint32_t edge_count) noexcept;

  Block(const Block&) = delete;
  Block& operator=(const Block&) = delete;

 private:
  Block(std::uint32_t id, std::uint32_t first, std::uint32_t count, std::uint32_t edges) noexcept
      : id_(id), first_(first), count_(count), edges_n_(edges) {}
  const std::uint32_t* offsets() const noexcept { return reinterpret_cast<const std::uint32_t*>(this + 1); }
  const AdjEdge* edges() const noexcept { return reinterpret_cast<const AdjEdge*>(offsets() + count_ + 1); }

  std::uint32_t id_, first_, count_, edges_n_;
};

static_assert(alignof(AdjEdge) <= alignof(std::uint32_t), "edges follow u32 offsets without padding");
static_assert(sizeof(AdjEdge) == 16, "AdjEdge layout changed: update the block size estimates in the docs");

inline std::uint32_t block_of(std::uint32_t node, std::uint32_t shift) noexcept { return node >> shift; }
inline std::uint32_t block_count(std::uint32_t nodes, std::uint32_t shift) noexcept {
  return (nodes + (1u << shift) - 1) >> shift;
}

}  // namespace graphion
