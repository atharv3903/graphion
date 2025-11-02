#pragma once
// How the QSBR cache frees and sizes each value type (blocks, per-node lists, test values).

#include <span>

#include "cache/block.h"
#include "cache/qsbr_cache.h"
#include "store/graph_store.h"

namespace graphion {

template <>
struct QsbrTraits<Block> {
  static void destroy(const Block* b) noexcept { Block::destroy(b); }
  static std::size_t bytes(const Block* b) noexcept { return b ? b->bytes() : 0; }
  static std::span<const AdjEdge> edges(const Block* b, std::uint32_t node) noexcept { return b->out(node); }
};

template <>
struct QsbrTraits<AdjList> {
  static void destroy(const AdjList* l) noexcept { delete l; }
  static std::size_t bytes(const AdjList* l) noexcept { return l ? sizeof(AdjList) + l->size() * sizeof(AdjEdge) : 0; }
  static std::span<const AdjEdge> edges(const AdjList* l, std::uint32_t) noexcept { return *l; }
};

}  // namespace graphion
