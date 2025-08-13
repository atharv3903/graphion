// adjprobe: how fast can the server read adjacency from MySQL, old layout vs new?
//
// Measures (prepared statements, latency per query in µs, after warm-up so InnoDB pages are cached):
//   node_v1      edges of one node, v1 layout: secondary index ix_src, then a PK lookup per row
//   node_v2      edges of one node, v2 layout: one range scan of the clustered primary key
//   block_v2     edges of 128 consecutive (Hilbert) nodes: ONE range query  src BETWEEN a AND a+127
//   block_v1_in  the same 128 nodes on the v1 layout with one IN-list query (best case for v1)
//   block_v1_n   the same 128 nodes the way v1's code actually fetched adjacency: 128 separate queries
//
// The block numbers are what stage 5's block cache will pay per miss, and why it pays off.

#include <CLI/CLI.hpp>
#include <fmt/format.h>

#include <chrono>
#include <cstdio>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "config/config.h"
#include "graph/csr_graph.h"
#include "store/mysql.h"
#include "util/stats.h"

using namespace graphion;
using Clock = std::chrono::steady_clock;

namespace {
double us_since(Clock::time_point t) { return std::chrono::duration<double, std::micro>(Clock::now() - t).count(); }

struct Probe {
  LatencySummary lat;
  double avg_rows = 0;
};

Probe measure(int warmup, int iters, const std::function<std::uint64_t(int)>& op) {
  for (int i = 0; i < warmup; ++i) op(i);
  std::vector<double> s;
  s.reserve(static_cast<std::size_t>(iters));
  std::uint64_t rows = 0;
  for (int i = 0; i < iters; ++i) {
    const auto t = Clock::now();
    rows += op(warmup + i);  // measured samples never repeat the warm-up samples
    s.push_back(us_since(t));
  }
  return {summarize(std::move(s)), static_cast<double>(rows) / iters};
}

std::uint64_t drain(mysql::Statement& st) {
  std::vector<mysql::Value> row;
  std::uint64_t n = 0;
  while (st.fetch(row)) ++n;
  return n;
}
}  // namespace

int main(int argc, char** argv) {
  std::string dir = "graph_out";
  int iters = 5000, block_iters = 1000, warmup = 1000;
  CLI::App app{"adjprobe: adjacency query latency, v1 vs v2 layout"};
  app.add_option("--dir", dir, "Directory with graph.bin");
  app.add_option("--iterations", iters, "Samples for single-node queries");
  app.add_option("--block-iterations", block_iters, "Samples for block queries");
  app.add_option("--warmup", warmup, "Warm-up iterations");
  CLI11_PARSE(app, argc, argv);

  ServerConfig cfg;
  cfg.db.user = "graphion";
  cfg.db.database = "graphion";
  cfg.db.port = 3307;
  apply_env(cfg);

  try {
    mysql::library_init();
    const auto g = load_graph(dir + "/graph.bin");
    mysql::Connection c(cfg.db);
    std::mt19937_64 rng(11);
    std::uniform_int_distribution<std::uint32_t> pick_node(0, g.n - 1);
    const std::uint32_t nblocks = (g.n + 127) / 128;
    std::uniform_int_distribution<std::uint32_t> pick_block(0, nblocks - 1);

    // Pre-draw the samples so all variants query the same nodes/blocks.
    std::vector<std::uint32_t> nodes(static_cast<std::size_t>(warmup + iters)), blocks(static_cast<std::size_t>(warmup + block_iters));
    for (auto& v : nodes) v = pick_node(rng);
    for (auto& b : blocks) b = pick_block(rng);

    auto v1_one = c.prepare("SELECT dst_node, distance_m, speed_kmph, closed FROM edges_v1 WHERE src_node = ?");
    auto v2_one = c.prepare(
        "SELECT dst_node, edge_seq, length_m, cur_speed_kmph, closed FROM edges WHERE src_node = ? ORDER BY edge_seq");
    auto v2_block = c.prepare(
        "SELECT src_node, dst_node, edge_seq, length_m, cur_speed_kmph, closed FROM edges "
        "WHERE src_node BETWEEN ? AND ? ORDER BY src_node, edge_seq");
    std::string in_sql = "SELECT src_node, dst_node, distance_m, speed_kmph, closed FROM edges_v1 WHERE src_node IN (";
    for (int i = 0; i < 128; ++i) in_sql += (i ? ",?" : "?");
    in_sql += ")";
    auto v1_in = c.prepare(in_sql);

    auto node_v1 = measure(warmup, iters, [&](int i) {
      std::vector<mysql::Value> p{mysql::Value{g.osm_id[nodes[static_cast<std::size_t>(i)]]}};
      v1_one->execute(p);
      return drain(*v1_one);
    });
    auto node_v2 = measure(warmup, iters, [&](int i) {
      std::vector<mysql::Value> p{mysql::Value{std::uint64_t{nodes[static_cast<std::size_t>(i)]}}};
      v2_one->execute(p);
      return drain(*v2_one);
    });
    auto block_range = [&](int i) {
      const std::uint64_t lo = std::uint64_t{blocks[static_cast<std::size_t>(i)]} * 128;
      const std::uint64_t hi = std::min<std::uint64_t>(lo + 127, g.n - 1);
      return std::pair{lo, hi};
    };
    auto block_v2 = measure(warmup / 4, block_iters, [&](int i) {
      auto [lo, hi] = block_range(i);
      std::vector<mysql::Value> p{mysql::Value{lo}, mysql::Value{hi}};
      v2_block->execute(p);
      return drain(*v2_block);
    });
    auto block_v1_in = measure(warmup / 4, block_iters, [&](int i) {
      auto [lo, hi] = block_range(i);
      std::vector<mysql::Value> p;
      for (std::uint64_t v = lo; v < lo + 128; ++v) {
        p.emplace_back(g.osm_id[std::min<std::uint64_t>(v, hi)]);  // pad the last block with repeats
      }
      v1_in->execute(p);
      return drain(*v1_in);
    });
    auto block_v1_n = measure(warmup / 10, block_iters / 5, [&](int i) {
      auto [lo, hi] = block_range(i);
      std::uint64_t rows = 0;
      for (std::uint64_t v = lo; v <= hi; ++v) {
        std::vector<mysql::Value> p{mysql::Value{g.osm_id[v]}};
        v1_one->execute(p);
        rows += drain(*v1_one);
      }
      return rows;
    });

    auto j = [](const Probe& p) {
      return fmt::format(R"({{"latency_us":{},"avg_rows":{:.2f}}})", to_json(p.lat), p.avg_rows);
    };
    std::printf("{\"graph_nodes\":%u,\"graph_edges\":%u,\n \"node_v1\":%s,\n \"node_v2\":%s,\n \"block_v2\":%s,\n"
                " \"block_v1_in\":%s,\n \"block_v1_n\":%s}\n",
                g.n, g.m, j(node_v1).c_str(), j(node_v2).c_str(), j(block_v2).c_str(), j(block_v1_in).c_str(),
                j(block_v1_n).c_str());
  } catch (const std::exception& e) {
    std::fprintf(stderr, "adjprobe: %s\n", e.what());
    return 1;
  }
  mysql::library_end();
  return 0;
}
