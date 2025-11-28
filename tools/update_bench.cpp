// update_bench (stage 8, E13a): throughput of the serialised changelog transaction.
//   update_bench --threads 8 --batch 1 --txns 2000        one edge per transaction, 8 writers
//   update_bench --threads 8 --batch 100 --txns 200       100 edges per transaction (one epoch each)
// Every transaction locks the graph_meta epoch row, so writers serialise by design; this measures
// what that costs and how much batching recovers. Modifies cur_speed_kmph of random edges (the
// measurement script restores base speeds afterwards).

#include <CLI/CLI.hpp>
#include <fmt/format.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "config/config.h"
#include "store/graph_store.h"
#include "store/mysql.h"
#include "util/stats.h"

using namespace graphion;
using Clock = std::chrono::steady_clock;

int main(int argc, char** argv) {
  int threads = 1;
  std::size_t batch = 1, txns = 1000;
  std::uint32_t edges = 24662;
  std::uint64_t seed = 1;
  std::string out, db_name;
  CLI::App app{"update_bench: changelog transaction throughput (single vs batch, writers)"};
  app.add_option("--threads", threads, "Concurrent writers")->check(CLI::Range(1, 64));
  app.add_option("--batch", batch, "Edges per transaction")->check(CLI::Range(1, 10000));
  app.add_option("--txns", txns, "Transactions in total");
  app.add_option("--edges", edges, "Edge ids are drawn from 0..edges-1");
  app.add_option("--seed", seed, "RNG seed");
  app.add_option("--db-name", db_name, "MySQL database");
  app.add_option("--out", out, "JSON output file");
  CLI11_PARSE(app, argc, argv);

  ServerConfig cfg;
  cfg.db.user = "graphion";
  cfg.db.database = "graphion";
  cfg.db.port = 3307;
  apply_env(cfg);
  if (!db_name.empty()) cfg.db.database = db_name;
  try {
    mysql::library_init();
    std::uint64_t e0 = 0;
    {
      mysql::Connection c(cfg.db);
      e0 = graph_store::committed_epoch(c);
    }
    std::atomic<std::size_t> next{0};
    std::mutex mu;
    std::vector<double> lat_ms;
    std::atomic<std::uint64_t> applied_edges{0};
    const auto t0 = Clock::now();
    std::vector<std::thread> ts;
    for (int t = 0; t < threads; ++t)
      ts.emplace_back([&, t] {
        mysql::ensure_thread_init();
        mysql::Connection c(cfg.db);
        std::mt19937_64 rng(seed * 1000 + static_cast<std::uint64_t>(t));
        std::uniform_int_distribution<std::uint32_t> edge(0, edges - 1), speed(10, 60);
        std::vector<double> mine;
        while (next.fetch_add(1) < txns) {
          std::vector<EdgeUpdate> ups(batch);
          for (auto& u : ups) u = EdgeUpdate{edge(rng), speed(rng), std::nullopt};
          const auto s = Clock::now();
          const auto r = graph_store::apply_updates(c, ups);
          mine.push_back(std::chrono::duration<double, std::milli>(Clock::now() - s).count());
          for (const auto& x : r.results) applied_edges += x.found ? 1 : 0;
        }
        std::lock_guard lk(mu);
        lat_ms.insert(lat_ms.end(), mine.begin(), mine.end());
      });
    for (auto& t : ts) t.join();
    const double wall = std::chrono::duration<double>(Clock::now() - t0).count();
    std::uint64_t e1 = 0;
    {
      mysql::Connection c(cfg.db);
      e1 = graph_store::committed_epoch(c);
    }
    const auto s = summarize(lat_ms);
    const std::string json = fmt::format(
        R"({{"threads":{},"batch":{},"txns":{},"wall_s":{:.3f},"txns_per_s":{:.1f},"edges_per_s":{:.1f},)"
        R"("epochs_added":{},"latency_ms":{{"p50":{:.3f},"p90":{:.3f},"p99":{:.3f},"max":{:.3f}}}}})",
        threads, batch, lat_ms.size(), wall, static_cast<double>(lat_ms.size()) / wall,
        static_cast<double>(applied_edges.load()) / wall, e1 - e0, s.p50, s.p90, s.p99, s.max);
    std::fprintf(stderr, "  threads=%d batch=%zu: %.1f txns/s, %.1f edges/s, p50 %.2f ms p99 %.2f ms, epochs +%llu\n", threads,
                 batch, static_cast<double>(lat_ms.size()) / wall, static_cast<double>(applied_edges.load()) / wall, s.p50,
                 s.p99, static_cast<unsigned long long>(e1 - e0));
    if (out.empty())
      std::printf("%s\n", json.c_str());
    else
      std::ofstream(out) << json << "\n";
  } catch (const std::exception& e) {
    std::fprintf(stderr, "update_bench: %s\n", e.what());
    return 1;
  }
  mysql::library_end();
  return 0;
}
