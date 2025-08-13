#include "ingest/db_loader.h"

#include <fmt/format.h>

#include <chrono>
#include <fstream>
#include <random>
#include <stdexcept>
#include <vector>

namespace graphion::ingest {

namespace {
using Clock = std::chrono::steady_clock;
double secs_since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

std::string trim(const std::string& s) {
  const auto b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

std::uint64_t count_rows(mysql::Connection& c, const std::string& table) {
  auto r = c.query("SELECT COUNT(*) FROM " + table);
  r.next();
  return std::stoull(std::string(r.get(0).value()));
}

std::uint64_t as_u64(const mysql::Value& v) {
  if (auto* u = std::get_if<std::uint64_t>(&v)) return *u;
  if (auto* i = std::get_if<std::int64_t>(&v)) return static_cast<std::uint64_t>(*i);
  throw std::runtime_error("verify: unexpected column type");
}
std::int64_t as_i64(const mysql::Value& v) {
  if (auto* i = std::get_if<std::int64_t>(&v)) return *i;
  if (auto* u = std::get_if<std::uint64_t>(&v)) return static_cast<std::int64_t>(*u);
  throw std::runtime_error("verify: unexpected column type");
}
}  // namespace

std::vector<std::string> split_sql_file(const std::string& path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot read " + path);
  std::vector<std::string> out;
  std::string line, cur;
  while (std::getline(in, line)) {
    const std::string t = trim(line);
    if (t.empty() || t.rfind("--", 0) == 0) continue;  // whole-line comment
    cur += line;
    cur += '\n';
    if (t.back() == ';') {
      cur = trim(cur);
      cur.pop_back();  // drop ';'
      out.push_back(cur);
      cur.clear();
    }
  }
  if (!trim(cur).empty()) out.push_back(trim(cur));
  return out;
}

LoadReport load_graph_into_db(mysql::Connection& c, const std::string& schema_sql_path, const std::string& dir,
                              const CsrGraph& g, std::uint32_t verify_samples, std::uint64_t seed) {
  LoadReport r;
  auto t = Clock::now();
  for (const auto& stmt : split_sql_file(schema_sql_path)) c.execute(stmt);
  r.t_schema = secs_since(t);

  // Bulk load. Rows in the TSVs are already in primary-key order, so InnoDB appends to the
  // clustered index instead of splitting pages; unique checks are deferred for speed.
  c.execute("SET unique_checks = 0");
  auto load = [&](const std::string& file, const std::string& table, const std::string& columns) {
    c.execute(fmt::format(R"(LOAD DATA LOCAL INFILE '{}/{}' INTO TABLE {} FIELDS TERMINATED BY '\t' )"
                          R"(LINES TERMINATED BY '\n' ({}))",
                          dir, file, table, columns));
  };
  t = Clock::now();
  load("nodes.tsv", "nodes", "node_id, osm_id, lat_e7, lon_e7");
  r.t_nodes = secs_since(t);
  t = Clock::now();
  load("edges.tsv", "edges",
       "src_node, edge_seq, dst_node, edge_id, length_m, base_speed_kmph, cur_speed_kmph, closed");
  r.t_edges = secs_since(t);
  t = Clock::now();
  load("edges_v1.tsv", "edges_v1", "src_node, dst_node, distance_m, speed_kmph, closed");
  r.t_edges_v1 = secs_since(t);
  c.execute("SET unique_checks = 1");

  t = Clock::now();
  const std::uint64_t cs = g.checksum();
  const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::system_clock::now().time_since_epoch()).count();
  c.execute(fmt::format(
      "INSERT INTO graph_meta (k, v) VALUES ('node_count',{}),('edge_count',{}),('block_shift',{}),"
      "('block_size',{}),('epoch',0),('checksum',{}),('min_lat_e7',{}),('min_lon_e7',{}),"
      "('max_lat_e7',{}),('max_lon_e7',{}),('loaded_at',{})",
      g.n, g.m, g.block_shift, 1u << g.block_shift, static_cast<std::int64_t>(cs), g.min_lat_e7, g.min_lon_e7,
      g.max_lat_e7, g.max_lon_e7, now));
  r.t_meta = secs_since(t);

  t = Clock::now();
  for (const char* tbl : {"nodes", "edges", "edges_v1", "graph_meta"}) {
    c.query(std::string("ANALYZE TABLE ") + tbl);  // refresh optimizer statistics (returns a result set)
  }
  r.t_analyze = secs_since(t);

  r.node_rows = count_rows(c, "nodes");
  r.edge_rows = count_rows(c, "edges");
  r.edge_v1_rows = count_rows(c, "edges_v1");
  t = Clock::now();
  r.verified_nodes = verify_db(c, g, verify_samples, seed);
  r.t_verify = secs_since(t);
  return r;
}

std::uint32_t verify_db(mysql::Connection& c, const CsrGraph& g, std::uint32_t samples, std::uint64_t seed) {
  if (count_rows(c, "nodes") != g.n) throw std::runtime_error("verify: nodes row count differs from graph");
  if (count_rows(c, "edges") != g.m) throw std::runtime_error("verify: edges row count differs from graph");
  if (count_rows(c, "edges_v1") != g.m) throw std::runtime_error("verify: edges_v1 row count differs from graph");

  auto node_q = c.prepare("SELECT osm_id, lat_e7, lon_e7 FROM nodes WHERE node_id = ?");
  auto adj_q = c.prepare(
      "SELECT dst_node, edge_id, length_m, base_speed_kmph FROM edges WHERE src_node = ? ORDER BY edge_seq");
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::uint32_t> pick(0, g.n ? g.n - 1 : 0);
  std::vector<mysql::Value> row;
  const std::uint32_t k = std::min(samples, g.n);
  for (std::uint32_t i = 0; i < k; ++i) {
    const std::uint32_t v = (i == 0) ? 0 : (i == 1 ? g.n - 1 : pick(rng));  // always check both ends
    std::vector<mysql::Value> p{mysql::Value{std::uint64_t{v}}};
    node_q->execute(p);
    if (!node_q->fetch(row)) throw std::runtime_error(fmt::format("verify: node {} missing", v));
    if (as_i64(row[0]) != g.osm_id[v] || as_i64(row[1]) != g.lat_e7[v] || as_i64(row[2]) != g.lon_e7[v])
      throw std::runtime_error(fmt::format("verify: node {} attributes differ", v));
    while (node_q->fetch(row)) {}

    adj_q->execute(p);
    std::uint32_t e = g.out_begin(v);
    while (adj_q->fetch(row)) {
      if (e >= g.out_end(v)) throw std::runtime_error(fmt::format("verify: node {} has extra edges in DB", v));
      if (as_u64(row[0]) != g.dst[e] || as_u64(row[1]) != e || as_u64(row[2]) != g.length_m[e] ||
          as_u64(row[3]) != g.speed_kmph[e])
        throw std::runtime_error(fmt::format("verify: edge {} of node {} differs", e, v));
      ++e;
    }
    if (e != g.out_end(v)) throw std::runtime_error(fmt::format("verify: node {} is missing edges in DB", v));
  }
  return k;
}

std::string to_json(const LoadReport& r) {
  return fmt::format(
      R"({{"rows":{{"nodes":{},"edges":{},"edges_v1":{}}},"verified_nodes":{},)"
      R"("seconds":{{"schema":{:.3f},"nodes":{:.3f},"edges":{:.3f},"edges_v1":{:.3f},"meta":{:.3f},"analyze":{:.3f},"verify":{:.3f}}}}})",
      r.node_rows, r.edge_rows, r.edge_v1_rows, r.verified_nodes, r.t_schema, r.t_nodes, r.t_edges, r.t_edges_v1,
      r.t_meta, r.t_analyze, r.t_verify);
}

}  // namespace graphion::ingest
