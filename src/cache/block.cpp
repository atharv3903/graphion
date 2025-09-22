#include "cache/block.h"

#include <algorithm>
#include <cassert>
#include <new>
#include <stdexcept>

#include "graph/csr_graph.h"

namespace graphion {

std::size_t Block::alloc_bytes(std::uint32_t node_count, std::uint32_t edge_count) noexcept {
  return sizeof(Block) + (std::size_t{node_count} + 1) * sizeof(std::uint32_t) + std::size_t{edge_count} * sizeof(AdjEdge);
}

std::shared_ptr<const Block> Block::build(std::uint32_t id, std::uint32_t first_node, std::uint32_t node_count,
                                          std::span<const BlockRow> rows) {
  if (node_count == 0) throw std::invalid_argument("Block::build: empty block");
  const auto edges = static_cast<std::uint32_t>(rows.size());
  void* mem = ::operator new(alloc_bytes(node_count, edges));
  Block* b = new (mem) Block(id, first_node, node_count, edges);
  auto* off = const_cast<std::uint32_t*>(b->offsets());
  auto* out = const_cast<AdjEdge*>(b->edges());

  // Counting pass: rows are sorted by src, so offsets are a running count.
  std::uint32_t local = 0;
  off[0] = 0;
  for (std::uint32_t i = 0; i < edges; ++i) {
    const std::uint32_t src = rows[i].src;
    if (src < first_node || src - first_node >= node_count || src - first_node < local) {
      b->~Block();
      ::operator delete(mem);
      throw std::invalid_argument("Block::build: rows not sorted by src or src outside the block");
    }
    while (local < src - first_node) off[++local] = i;  // close nodes before src (incl. edgeless ones)
    out[i] = rows[i].edge;
  }
  while (local < node_count) off[++local] = edges;
  return std::shared_ptr<const Block>(b, [](const Block* p) {
    p->~Block();
    ::operator delete(const_cast<Block*>(p));
  });
}

std::shared_ptr<const Block> Block::from_csr(const CsrGraph& g, std::uint32_t id, std::uint32_t shift) {
  const std::uint32_t first = id << shift;
  if (first >= g.n) throw std::out_of_range("Block::from_csr: block id beyond the graph");
  const std::uint32_t count = std::min<std::uint32_t>(1u << shift, g.n - first);
  std::vector<BlockRow> rows;
  for (std::uint32_t v = first; v < first + count; ++v)
    for (auto e = g.out_begin(v); e < g.out_end(v); ++e) rows.push_back({v, AdjEdge{g.dst[e], g.cost_ms(e), g.length_m[e], e}});
  return build(id, first, count, rows);
}

std::span<const AdjEdge> Block::out(std::uint32_t node) const noexcept {
  assert(contains(node));
  const std::uint32_t local = node - first_;
  const std::uint32_t* off = offsets();
  return {edges() + off[local], edges() + off[local + 1]};
}

}  // namespace graphion
