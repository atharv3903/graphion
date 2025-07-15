// dbprobe: measures the cost of talking to MySQL from this machine, as a baseline for later stages.
// Every adjacency-cache miss in stage 3+ costs at least one prepared-statement round trip; this tool
// measures what one round trip costs, so cache hit ratios can be translated into latency.
//
// Measures (each as a latency distribution, microseconds):
//   connect          open + authenticate a new connection (why we pool connections)
//   ping             mysql_ping round trip (minimal protocol round trip)
//   select1_text     "SELECT 1" via the text protocol (parse + plan every time)
//   select1_prepared "SELECT 1" via a prepared statement (parsed once)
//   pk_lookup        prepared point lookup by primary key on a 10k-row table (closest to stage 3's query)
//
// Output: one JSON object on stdout (scripts/measure_stage1.sh saves it under evidence/).

#include <CLI/CLI.hpp>
#include <fmt/format.h>

#include <chrono>
#include <cstdio>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "config/config.h"
#include "store/mysql.h"
#include "util/stats.h"

using namespace graphion;
using Clock = std::chrono::steady_clock;

namespace {

double us_since(Clock::time_point t0) {
  return std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
}

LatencySummary measure(int warmup, int iters, const std::function<void()>& op) {
  for (int i = 0; i < warmup; ++i) op();
  std::vector<double> samples;
  samples.reserve(static_cast<std::size_t>(iters));
  for (int i = 0; i < iters; ++i) {
    const auto t0 = Clock::now();
    op();
    samples.push_back(us_since(t0));
  }
  return summarize(std::move(samples));
}

}  // namespace

int main(int argc, char** argv) {
  int iters = 20000, warmup = 2000, connects = 200, table_rows = 10000;
  CLI::App app{"dbprobe: MySQL round-trip latency baseline"};
  app.add_option("--iterations", iters, "Samples per measurement");
  app.add_option("--warmup", warmup, "Unmeasured iterations before each measurement");
  app.add_option("--connects", connects, "Samples for the connect measurement");
  app.add_option("--table-rows", table_rows, "Rows in the probe table for pk_lookup");
  CLI11_PARSE(app, argc, argv);

  ServerConfig cfg;
  cfg.db.user = "graphion";
  cfg.db.database = "graphion";
  cfg.db.port = 3307;
  apply_env(cfg);
  mysql::library_init();

  try {
    auto connect = measure(5, connects, [&] { mysql::Connection c(cfg.db); });

    mysql::Connection conn(cfg.db);
    auto ping = measure(warmup, iters, [&] { conn.ping(); });

    auto select1_text = measure(warmup, iters, [&] {
      auto r = conn.query("SELECT 1");
      r.next();
    });

    auto st = conn.prepare("SELECT 1");
    std::vector<mysql::Value> row;
    auto select1_prepared = measure(warmup, iters, [&] {
      st->execute();
      while (st->fetch(row)) {}
    });

    // Probe table: id -> (a, b) like an adjacency row, InnoDB clustered on id.
    conn.execute("DROP TABLE IF EXISTS dbprobe_rows");
    conn.execute("CREATE TABLE dbprobe_rows (id INT UNSIGNED PRIMARY KEY, a INT UNSIGNED, b INT UNSIGNED) ENGINE=InnoDB");
    {
      auto ins = conn.prepare("INSERT INTO dbprobe_rows VALUES (?, ?, ?)");
      conn.execute("START TRANSACTION");
      for (int i = 0; i < table_rows; ++i) {
        std::vector<mysql::Value> p{mysql::Value{std::uint64_t(i)}, mysql::Value{std::uint64_t(i * 7)},
                                    mysql::Value{std::uint64_t(i * 13)}};
        ins->execute(p);
      }
      conn.execute("COMMIT");
    }
    auto lookup = conn.prepare("SELECT a, b FROM dbprobe_rows WHERE id = ?");
    std::mt19937 rng(42);
    std::uniform_int_distribution<int> pick(0, table_rows - 1);
    auto pk_lookup = measure(warmup, iters, [&] {
      std::vector<mysql::Value> p{mysql::Value{std::uint64_t(pick(rng))}};
      lookup->execute(p);
      while (lookup->fetch(row)) {}
    });
    conn.execute("DROP TABLE IF EXISTS dbprobe_rows");

    std::printf(
        "{\"unit\":\"us\",\"iterations\":%d,\"warmup\":%d,\"table_rows\":%d,\n"
        " \"connect\":%s,\n \"ping\":%s,\n \"select1_text\":%s,\n \"select1_prepared\":%s,\n \"pk_lookup\":%s}\n",
        iters, warmup, table_rows, to_json(connect).c_str(), to_json(ping).c_str(), to_json(select1_text).c_str(),
        to_json(select1_prepared).c_str(), to_json(pk_lookup).c_str());
  } catch (const mysql::Error& e) {
    std::fprintf(stderr, "dbprobe: %s\n", e.what());
    return 1;
  }
  mysql::library_end();
  return 0;
}
