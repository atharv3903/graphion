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
  std::uint64_t epoch = 0;  // stage 8: changelog seq of the transaction that applied it (0 = not applied)
};

// Stage 8: a batch applied in ONE transaction under ONE epoch.
struct UpdateBatchResult {
  std::uint64_t epoch = 0;  // the new epoch; unchanged (= the committed epoch) if no edge was found
  std::vector<EdgeUpdateResult> results;  // one per input update, same order
};

// Stage 8: one row of graph_changelog.
struct ChangeRow {
  std::uint64_t seq = 0;
  std::uint32_t pos = 0, edge_id = 0, src_node = 0, dst_node = 0, old_cost_ms = 0, new_cost_ms = 0;
  std::int64_t created_ms = 0;  // commit-time timestamp (ms since the Unix epoch), from MySQL
};
constexpr std::uint32_t kClosedCost = 0xFFFFFFFFu;

namespace graph_store {

// Open (not closed) outgoing edges of `node`, in edge_seq order. One prepared query: a range scan of
// the clustered primary key (src_node, edge_seq).
AdjList load_adjacency(mysql::Connection& c, std::uint32_t node);

// Open outgoing edges of nodes [first, first + count) as (src, edge), in (src_node, edge_seq) order.
// One prepared query = one range scan of the clustered primary key: the rows of 128 consecutive
// nodes are physically contiguous (stage 2 schema). Used to build a cache Block (stage 5).
std::vector<BlockRow> load_block_rows(mysql::Connection& c, std::uint32_t first, std::uint32_t count);

// Stage 8 write transaction (#6), one transaction for the whole batch:
//   START TRANSACTION
//   SELECT v FROM graph_meta WHERE k='epoch' FOR UPDATE      -- writers serialise here: seq = v + 1
//   per update: SELECT ... FROM edges WHERE edge_id=? FOR UPDATE; UPDATE edges ...;
//               INSERT INTO graph_changelog (seq, pos, ...)  -- old/new travel cost
//   UPDATE graph_meta SET v = seq WHERE k='epoch'            -- only if at least one edge was found
//   COMMIT
// Caches are NOT invalidated here: every server's changelog tailer does that after the commit
// (stage 3's argument for invalidating after commit still holds, just later). Unknown edges get
// found=false; a batch with no known edge rolls back and leaves the epoch unchanged.
// Throws std::invalid_argument (before touching the DB) for a speed outside 1..255.
UpdateBatchResult apply_updates(mysql::Connection& c, const std::vector<EdgeUpdate>& updates);

// One update = a batch of one (kept for the single-edge API and the earlier tests).
EdgeUpdateResult update_edge(mysql::Connection& c, const EdgeUpdate& u);

// The committed graph epoch (graph_meta 'epoch'): every changelog seq <= it is committed.
std::uint64_t committed_epoch(mysql::Connection& c);

// Changelog rows with after < seq <= upto, in (seq, pos) order.
std::vector<ChangeRow> read_changes(mysql::Connection& c, std::uint64_t after, std::uint64_t upto);

std::optional<std::uint32_t> node_by_osm(mysql::Connection& c, std::int64_t osm_id);

GraphMeta load_meta(mysql::Connection& c);

}  // namespace graph_store
}  // namespace graphion
