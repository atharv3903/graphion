#pragma once
// SQL access for routing: adjacency reads, edge updates, metadata. Stateless; every call takes the
// caller's (pooled, single-thread) Connection and uses its per-connection prepared statements.

#include <cstdint>
#include <optional>
#include <vector>

#include "store/mysql.h"

namespace graphion {

// One outgoing edge as the search needs it. Cost is computed once, at load time.
struct AdjEdge {
  std::uint32_t dst;
  std::uint32_t cost_ms;   // travel time at the current speed
  std::uint32_t length_m;
  std::uint32_t edge_id;
};
using AdjList = std::vector<AdjEdge>;

// One edge row as loaded for a cache block (stage 5): its source node and the edge.
struct BlockRow {
  std::uint32_t src;
  AdjEdge edge;
};

struct GraphMeta {
  std::uint32_t node_count = 0;
  std::uint32_t edge_count = 0;
  std::uint64_t checksum = 0;  // of the graph.bin the DB was loaded from
};

struct EdgeUpdate {
  std::uint32_t edge_id = 0;
  std::optional<std::uint32_t> speed_kmph;  // new current speed (1..255)
  std::optional<bool> closed;
};

struct EdgeUpdateResult {
  bool found = false;
  std::uint32_t src_node = 0, dst_node = 0, speed_kmph = 0;
  bool closed = false;
};

namespace graph_store {

// Open (not closed) outgoing edges of `node`, in edge_seq order. One prepared query: a range scan of
// the clustered primary key (src_node, edge_seq).
AdjList load_adjacency(mysql::Connection& c, std::uint32_t node);

// Open outgoing edges of nodes [first, first + count) as (src, edge), in (src_node, edge_seq) order.
// One prepared query = one range scan of the clustered primary key: the rows of 128 consecutive
// nodes are physically contiguous (stage 2 schema). Used to build a cache Block (stage 5).
std::vector<BlockRow> load_block_rows(mysql::Connection& c, std::uint32_t first, std::uint32_t count);

// Applies the update in one transaction (row locked with SELECT ... FOR UPDATE, then UPDATE).
// Returns found=false if no such edge. The caller invalidates caches AFTER this returns (= after
// commit): invalidating before commit would let a concurrent reader re-cache the old row.
EdgeUpdateResult update_edge(mysql::Connection& c, const EdgeUpdate& u);

std::optional<std::uint32_t> node_by_osm(mysql::Connection& c, std::int64_t osm_id);

GraphMeta load_meta(mysql::Connection& c);

}  // namespace graph_store
}  // namespace graphion
