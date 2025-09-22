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

EdgeUpdateResult update_edge(mysql::Connection& c, const EdgeUpdate& u) {
  if (u.speed_kmph && (*u.speed_kmph < 1 || *u.speed_kmph > 255))
    throw std::invalid_argument("speed_kmph must be in 1..255");
  EdgeUpdateResult r;
  c.execute("START TRANSACTION");
  try {
    auto& sel = c.prepared("SELECT src_node, dst_node, cur_speed_kmph, closed FROM edges WHERE edge_id = ? FOR UPDATE");
    std::vector<mysql::Value> p{mysql::Value{std::uint64_t{u.edge_id}}};
    sel.execute(p);
    std::vector<mysql::Value> row;
    if (!sel.fetch(row)) {
      c.execute("ROLLBACK");
      return r;  // found = false
    }
    while (sel.fetch(row)) {}
    r.found = true;
    r.src_node = static_cast<std::uint32_t>(u64(row[0]));
    r.dst_node = static_cast<std::uint32_t>(u64(row[1]));
    r.speed_kmph = u.speed_kmph.value_or(static_cast<std::uint32_t>(u64(row[2])));
    r.closed = u.closed.value_or(u64(row[3]) != 0);

    auto& upd = c.prepared("UPDATE edges SET cur_speed_kmph = ?, closed = ? WHERE edge_id = ?");
    std::vector<mysql::Value> q{mysql::Value{std::uint64_t{r.speed_kmph}}, mysql::Value{std::uint64_t{r.closed ? 1u : 0u}},
                                mysql::Value{std::uint64_t{u.edge_id}}};
    upd.execute(q);
    c.execute("COMMIT");
  } catch (...) {
    try {
      c.execute("ROLLBACK");
    } catch (...) {
    }
    throw;
  }
  return r;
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
