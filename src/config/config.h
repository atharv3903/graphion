#pragma once
// Server configuration from command-line flags and environment.
// The DB password is read ONLY from the environment (GRAPHION_DB_PASSWORD): command-line
// arguments are visible to every user via `ps` and /proc/<pid>/cmdline.

#include <cstddef>
#include <string>
#include <variant>
#include <vector>

#include "store/mysql.h"

namespace graphion {

struct ServerConfig {
  std::string listen_host = "0.0.0.0";
  unsigned port = 8080;
  std::size_t io_threads = 4;        // Drogon event loops (socket I/O, HTTP parsing)
  std::size_t workers = 8;           // blocking work (DB now, search from stage 3)
  std::size_t queue_capacity = 4096; // pending tasks before try_submit fails -> 503
  std::size_t db_pool_size = 16;
  std::size_t db_prewarm = 4;
  unsigned db_acquire_timeout_ms = 200;
  std::string log_level = "warn";
  mysql::ConnParams db;
  // stage 3: routing
  std::size_t adj_entries = 2048;      // tier-2 adjacency cache capacity (entries: nodes or blocks)
  // stage 5: tier-2 granularity. "block" (default): an entry holds 2^block_shift consecutive nodes;
  // "node": one node per entry (the Go v1 design, kept for comparison).
  std::string adj_granularity = "block";
  unsigned block_shift = 7;            // 128 nodes per block
  // tier-2 implementation: "qsbr" (default, stage 7, #5), "sharded" (stage 6, #4), "global" (stages 3-5).
  std::string adj_cache = "qsbr";
  std::size_t qsbr_retire_budget_mb = 64;  // qsbr: retired-but-unfreed memory cap
  std::size_t adj_shards = 16;
  bool sampled_promotion = true;       // --no-sampled-promotion: promote on every hit (exclusive lock)
  unsigned promote_gap_ticks = 1;      // 1 tick ~ 1.05 ms
  bool coalesce_misses = true;         // --no-coalesce: concurrent misses each load from MySQL
  std::size_t route_entries = 65536;   // tier-1 route cache capacity
  bool route_cache = true;             // --no-route-cache disables tier 1 (experiments)
  bool epoch_checked_fills = true;     // --no-fill-check reproduces v1's stale-fill race (experiments only)
  bool enable_debug = false;           // exposes POST /debug/cache/clear
  // stage 8: changelog tailer and read-your-writes
  unsigned tail_interval_ms = 50;      // tailer poll period = bound on staleness across servers
  unsigned min_epoch_timeout_ms = 2000;  // /v1/route?min_epoch= waits at most this long
  unsigned ready_max_tailer_age_ms = 2000;  // /readyz fails if the tailer has not polled for longer
};

struct ParseExit {  // returned when parsing printed help or an error
  int code;
  std::string message;
};

// Parses argv-style arguments (args[0] = program name). Never calls exit().
std::variant<ServerConfig, ParseExit> parse_config(const std::vector<std::string>& args);

// Fills DB fields from GRAPHION_DB_* environment variables (password, and defaults for others).
void apply_env(ServerConfig& cfg);

std::string describe(const ServerConfig& cfg);  // for the startup log; never includes the password

}  // namespace graphion
