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

  CLI::App app{"graphion-server: multi-tier routing engine (stage 1 skeleton)"};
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
  return cfg;
}

std::string describe(const ServerConfig& c) {
  return fmt::format(
      "listen={}:{} io_threads={} workers={} queue_capacity={} db={}@{}:{}/{} pool={} prewarm={} "
      "acquire_timeout_ms={} password={}",
      c.listen_host, c.port, c.io_threads, c.workers, c.queue_capacity, c.db.user, c.db.host, c.db.port,
      c.db.database, c.db_pool_size, c.db_prewarm, c.db_acquire_timeout_ms,
      c.db.password.empty() ? "(empty)" : "(set)");
}

}  // namespace graphion
