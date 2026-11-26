#include "config/config.h"

#include <CLI/CLI.hpp>
#include <fmt/format.h>

#include <cstdlib>

namespace graphion {

namespace {
const char* env_or(const char* name, const char* fallback) {
  const char* v = std::getenv(name);
  return (v && *v) ? v : fallback;
}
}  // namespace

void apply_env(ServerConfig& cfg) {
  cfg.db.host = env_or("GRAPHION_DB_HOST", cfg.db.host.c_str());
  cfg.db.port = static_cast<unsigned>(std::atoi(env_or("GRAPHION_DB_PORT", std::to_string(cfg.db.port).c_str())));
  cfg.db.user = env_or("GRAPHION_DB_USER", cfg.db.user.c_str());
  cfg.db.database = env_or("GRAPHION_DB_NAME", cfg.db.database.c_str());
  cfg.db.password = env_or("GRAPHION_DB_PASSWORD", "");
}

std::variant<ServerConfig, ParseExit> parse_config(const std::vector<std::string>& args) {
  ServerConfig cfg;
  cfg.db.user = "graphion";
  cfg.db.database = "graphion";
  cfg.db.port = 3307;
  apply_env(cfg);  // env provides defaults; flags override

  CLI::App app{"graphion-server: multi-tier routing engine (stage 8)"};
  bool no_route_cache = false, no_fill_check = false, no_sampled = false, no_coalesce = false;
  app.add_option("--tail-interval-ms", cfg.tail_interval_ms, "Changelog tailer poll period (ms)")->check(CLI::Range(1, 60000));
  app.add_option("--min-epoch-timeout-ms", cfg.min_epoch_timeout_ms, "Max wait for ?min_epoch= (ms)")->check(CLI::Range(0, 60000));
  app.add_option("--ready-max-tailer-age-ms", cfg.ready_max_tailer_age_ms, "/readyz fails if the tailer is older (ms)")
      ->check(CLI::Range(1, 600000));
  app.add_option("--adj-cache", cfg.adj_cache, "Tier-2 implementation: qsbr (default), sharded or global (one mutex)")
      ->check(CLI::IsMember({"qsbr", "sharded", "global"}));
  app.add_option("--adj-shards", cfg.adj_shards, "Shards of the sharded cache")->check(CLI::Range(1, 1024));
  app.add_option("--qsbr-retire-budget-mb", cfg.qsbr_retire_budget_mb, "QSBR: max retired-but-unfreed MB before fills stop evicting")->check(CLI::Range(1, 1 << 16));
  app.add_flag("--no-sampled-promotion", no_sampled, "Sharded: promote on every hit (exact LRU per shard)");
  app.add_option("--promote-gap-ticks", cfg.promote_gap_ticks, "Sharded: min ticks (~1 ms) between promotions of an entry");
  app.add_flag("--no-coalesce", no_coalesce, "Sharded: do not coalesce concurrent misses");
  app.add_option("--adj-entries", cfg.adj_entries, "Adjacency cache capacity (entries: nodes or blocks)")
      ->check(CLI::Range(1, 1 << 26));
  app.add_option("--adj-granularity", cfg.adj_granularity, "Adjacency cache unit: block (default) or node (v1)")
      ->check(CLI::IsMember({"block", "node"}));
  app.add_option("--block-shift", cfg.block_shift, "Nodes per block = 2^shift (default 7 = 128)")->check(CLI::Range(0, 16));
  app.add_option("--route-entries", cfg.route_entries, "Route cache capacity")->check(CLI::Range(1, 1 << 26));
  app.add_flag("--no-route-cache", no_route_cache, "Disable the route cache (tier 1)");
  app.add_flag("--no-fill-check", no_fill_check, "Disable epoch-checked cache fills (reproduces v1's race)");
  app.add_flag("--enable-debug", cfg.enable_debug, "Enable /debug/cache/clear");
  app.add_option("--host", cfg.listen_host, "Listen address");
  app.add_option("--port", cfg.port, "Listen port")->check(CLI::Range(1, 65535));
  app.add_option("--io-threads", cfg.io_threads, "HTTP event-loop threads")->check(CLI::Range(1, 256));
  app.add_option("--workers", cfg.workers, "Blocking worker threads")->check(CLI::Range(1, 1024));
  app.add_option("--queue-capacity", cfg.queue_capacity, "Max queued tasks")->check(CLI::Range(1, 1 << 20));
  app.add_option("--db-host", cfg.db.host, "MySQL host");
  app.add_option("--db-port", cfg.db.port, "MySQL port");
  app.add_option("--db-user", cfg.db.user, "MySQL user");
  app.add_option("--db-name", cfg.db.database, "MySQL database");
  app.add_option("--db-pool-size", cfg.db_pool_size, "Max MySQL connections")->check(CLI::Range(1, 1024));
  app.add_option("--db-prewarm", cfg.db_prewarm, "Connections opened at startup");
  app.add_option("--db-acquire-timeout-ms", cfg.db_acquire_timeout_ms, "Wait for a free connection");
  app.add_option("--log-level", cfg.log_level, "trace|debug|info|warn|error")
      ->check(CLI::IsMember({"trace", "debug", "info", "warn", "error"}));

  std::vector<std::string> rev(args.rbegin(), args.rend() - 1);  // CLI11 parses a reversed vector without argv[0]
  try {
    app.parse(rev);
  } catch (const CLI::ParseError& e) {
    return ParseExit{e.get_exit_code(), e.get_exit_code() == 0 ? app.help() : std::string(e.what())};
  }
  if (cfg.db_prewarm > cfg.db_pool_size) cfg.db_prewarm = cfg.db_pool_size;
  cfg.route_cache = !no_route_cache;
  cfg.epoch_checked_fills = !no_fill_check;
  cfg.sampled_promotion = !no_sampled;
  cfg.coalesce_misses = !no_coalesce;
  return cfg;
}

std::string describe(const ServerConfig& c) {
  return fmt::format(
      "listen={}:{} io_threads={} workers={} queue_capacity={} db={}@{}:{}/{} pool={} prewarm={} "
      "acquire_timeout_ms={} password={} adj_granularity={} block_shift={} adj_entries={} adj_cache={} shards={} "
      "sampled_promotion={} coalesce={} route_entries={} route_cache={} fill_check={} debug={}",
      c.listen_host, c.port, c.io_threads, c.workers, c.queue_capacity, c.db.user, c.db.host, c.db.port,
      c.db.database, c.db_pool_size, c.db_prewarm, c.db_acquire_timeout_ms,
      c.db.password.empty() ? "(empty)" : "(set)", c.adj_granularity, c.block_shift, c.adj_entries, c.adj_cache,
      c.adj_shards, c.sampled_promotion, c.coalesce_misses, c.route_entries, c.route_cache, c.epoch_checked_fills,
      c.enable_debug);
}

}  // namespace graphion
