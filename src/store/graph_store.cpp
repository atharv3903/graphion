#include "store/graph_store.h"

#include <stdexcept>
#include <string>

#include "graph/csr_graph.h"

namespace graphion::graph_store {

namespace {
std::uint64_t u64(const mysql::Value& v) {
  if (auto* u = std::get_if<std::uint64_t>(&v)) return *u;
  if (auto* i = std::get_if<std::int64_t>(&v)) return static_cast<std::uint64_t>(*i);
  throw std::runtime_error("graph_store: unexpected NULL or non-integer column");
}

const std::string kAdjSql =
    "SELECT dst_node, edge_id, length_m, cur_speed_kmph FROM edges "
    "WHERE src_node = ? AND closed = 0 ORDER BY edge_seq";
}  // namespace

AdjList load_adjacency(mysql::Connection& c, std::uint32_t node) {
  auto& st = c.prepared(kAdjSql);
  std::vector<mysql::Value> p{mysql::Value{std::uint64_t{node}}};
  st.execute(p);
  AdjList out;
  std::vector<mysql::Value> row;
  while (st.fetch(row)) {
    const auto length = static_cast<std::uint32_t>(u64(row[2]));
    const auto speed = static_cast<std::uint32_t>(u64(row[3]));
    out.push_back(AdjEdge{static_cast<std::uint32_t>(u64(row[0])), travel_time_ms(length, speed), length,
                          static_cast<std::uint32_t>(u64(row[1]))});
  }
  return out;
}

std::vector<BlockRow> load_block_rows(mysql::Connection& c, std::uint32_t first, std::uint32_t count) {
  auto& st = c.prepared(
      "SELECT src_node, dst_node, edge_id, length_m, cur_speed_kmph FROM edges "
      "WHERE src_node >= ? AND src_node < ? AND closed = 0 ORDER BY src_node, edge_seq");
  std::vector<mysql::Value> p{mysql::Value{std::uint64_t{first}}, mysql::Value{std::uint64_t{first} + count}};
  st.execute(p);
  std::vector<BlockRow> out;
  out.reserve(std::size_t{count} * 3);
  std::vector<mysql::Value> row;
  while (st.fetch(row)) {
    const auto length = static_cast<std::uint32_t>(u64(row[3]));
    const auto speed = static_cast<std::uint32_t>(u64(row[4]));
    out.push_back(BlockRow{static_cast<std::uint32_t>(u64(row[0])),
                           AdjEdge{static_cast<std::uint32_t>(u64(row[1])), travel_time_ms(length, speed), length,
                                   static_cast<std::uint32_t>(u64(row[2]))}});
  }
  return out;
}

UpdateBatchResult apply_updates(mysql::Connection& c, const std::vector<EdgeUpdate>& updates) {
  for (const auto& u : updates)
    if (u.speed_kmph && (*u.speed_kmph < 1 || *u.speed_kmph > 255))
      throw std::invalid_argument("speed_kmph must be in 1..255");
  if (updates.size() > 65535) throw std::invalid_argument("batch too large (max 65535 edges)");
  UpdateBatchResult out;
  out.results.resize(updates.size());
  c.execute("START TRANSACTION");
  try {
    // Serialisation point: every writer locks this one row, so seq order = commit order, gapless.
    std::uint64_t epoch = 0;
    {
      auto& lock = c.prepared("SELECT v FROM graph_meta WHERE k = 'epoch' FOR UPDATE");
      std::vector<mysql::Value> none;
      lock.execute(none);
      std::vector<mysql::Value> row;
      bool have = false;
      while (lock.fetch(row)) {
        epoch = u64(row[0]);
        have = true;
      }
      if (!have) throw std::runtime_error("graph_meta has no 'epoch' row: run scripts/migrate_stage8.sh");
    }
    const std::uint64_t seq = epoch + 1;
    std::uint32_t pos = 0;
    auto& sel = c.prepared("SELECT src_node, dst_node, length_m, cur_speed_kmph, closed FROM edges WHERE edge_id = ? FOR UPDATE");
    auto& upd = c.prepared("UPDATE edges SET cur_speed_kmph = ?, closed = ? WHERE edge_id = ?");
    auto& log = c.prepared(
        "INSERT INTO graph_changelog (seq, pos, edge_id, src_node, dst_node, old_cost_ms, new_cost_ms) VALUES (?, ?, ?, ?, ?, ?, ?)");
    for (std::size_t i = 0; i < updates.size(); ++i) {
      const auto& u = updates[i];
      std::vector<mysql::Value> p{mysql::Value{std::uint64_t{u.edge_id}}};
      sel.execute(p);
      std::vector<mysql::Value> row;
      if (!sel.fetch(row)) continue;  // unknown edge: found = false
      while (sel.fetch(row)) {}
      EdgeUpdateResult& r = out.results[i];
      r.found = true;
      r.src_node = static_cast<std::uint32_t>(u64(row[0]));
      r.dst_node = static_cast<std::uint32_t>(u64(row[1]));
      const auto length = static_cast<std::uint32_t>(u64(row[2]));
      const auto old_speed = static_cast<std::uint32_t>(u64(row[3]));
      const bool old_closed = u64(row[4]) != 0;
      r.speed_kmph = u.speed_kmph.value_or(old_speed);
      r.closed = u.closed.value_or(old_closed);
      r.epoch = seq;
      const std::uint32_t old_cost = old_closed ? kClosedCost : travel_time_ms(length, old_speed);
      const std::uint32_t new_cost = r.closed ? kClosedCost : travel_time_ms(length, r.speed_kmph);

      std::vector<mysql::Value> q{mysql::Value{std::uint64_t{r.speed_kmph}}, mysql::Value{std::uint64_t{r.closed ? 1u : 0u}},
                                  mysql::Value{std::uint64_t{u.edge_id}}};
      upd.execute(q);
      std::vector<mysql::Value> l{mysql::Value{seq},
                                  mysql::Value{std::uint64_t{pos++}},
                                  mysql::Value{std::uint64_t{u.edge_id}},
                                  mysql::Value{std::uint64_t{r.src_node}},
                                  mysql::Value{std::uint64_t{r.dst_node}},
                                  mysql::Value{std::uint64_t{old_cost}},
                                  mysql::Value{std::uint64_t{new_cost}}};
      log.execute(l);
    }
    if (pos == 0) {  // nothing applied: no epoch bump
      c.execute("ROLLBACK");
      out.epoch = epoch;
      return out;
    }
    auto& bump = c.prepared("UPDATE graph_meta SET v = ? WHERE k = 'epoch'");
    std::vector<mysql::Value> b{mysql::Value{seq}};
    bump.execute(b);
    c.execute("COMMIT");
    out.epoch = seq;
  } catch (...) {
    try {
      c.execute("ROLLBACK");
    } catch (...) {
    }
    throw;
  }
  return out;
}

EdgeUpdateResult update_edge(mysql::Connection& c, const EdgeUpdate& u) { return apply_updates(c, {u}).results[0]; }

std::uint64_t committed_epoch(mysql::Connection& c) {
  auto& st = c.prepared("SELECT v FROM graph_meta WHERE k = 'epoch'");
  std::vector<mysql::Value> none;
  st.execute(none);
  std::vector<mysql::Value> row;
  std::uint64_t e = 0;
  while (st.fetch(row)) e = u64(row[0]);
  return e;
}

std::vector<ChangeRow> read_changes(mysql::Connection& c, std::uint64_t after, std::uint64_t upto) {
  auto& st = c.prepared(
      "SELECT seq, pos, edge_id, src_node, dst_node, old_cost_ms, new_cost_ms, "
      "CAST(UNIX_TIMESTAMP(created_at) * 1000 AS UNSIGNED) FROM graph_changelog "
      "WHERE seq > ? AND seq <= ? ORDER BY seq, pos");
  std::vector<mysql::Value> p{mysql::Value{after}, mysql::Value{upto}};
  st.execute(p);
  std::vector<ChangeRow> out;
  std::vector<mysql::Value> row;
  while (st.fetch(row)) {
    ChangeRow r;
    r.seq = u64(row[0]);
    r.pos = static_cast<std::uint32_t>(u64(row[1]));
    r.edge_id = static_cast<std::uint32_t>(u64(row[2]));
    r.src_node = static_cast<std::uint32_t>(u64(row[3]));
    r.dst_node = static_cast<std::uint32_t>(u64(row[4]));
    r.old_cost_ms = static_cast<std::uint32_t>(u64(row[5]));
    r.new_cost_ms = static_cast<std::uint32_t>(u64(row[6]));
    r.created_ms = static_cast<std::int64_t>(u64(row[7]));
    out.push_back(r);
  }
  return out;
}

std::optional<std::uint32_t> node_by_osm(mysql::Connection& c, std::int64_t osm_id) {
  auto& st = c.prepared("SELECT node_id FROM nodes WHERE osm_id = ?");
  std::vector<mysql::Value> p{mysql::Value{osm_id}};
  st.execute(p);
  std::vector<mysql::Value> row;
  std::optional<std::uint32_t> out;
  while (st.fetch(row)) out = static_cast<std::uint32_t>(u64(row[0]));
  return out;
}

GraphMeta load_meta(mysql::Connection& c) {
  GraphMeta m;
  auto r = c.query("SELECT k, v FROM graph_meta");
  bool have_nodes = false;
  while (r.next()) {
    const std::string k(r.get(0).value_or(""));
    const std::string v(r.get(1).value_or("0"));
    if (k == "node_count") {
      m.node_count = static_cast<std::uint32_t>(std::stoul(v));
      have_nodes = true;
    } else if (k == "edge_count") {
      m.edge_count = static_cast<std::uint32_t>(std::stoul(v));
    } else if (k == "checksum") {
      m.checksum = static_cast<std::uint64_t>(std::stoll(v));
    }
  }
  if (!have_nodes) throw std::runtime_error("graph_meta has no node_count: load the graph first (scripts/build_graph.sh)");
  return m;
}

}  // namespace graphion::graph_store
