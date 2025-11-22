// graphion-server — stage 1 skeleton.
//
// Threads at runtime:
//   * Drogon I/O threads (--io-threads): accept connections, parse HTTP, run cheap handlers.
//   * Worker threads (--workers): run blocking work handed over by handlers (DB calls).
//   * main thread: setup, then blocks in app().run() until SIGINT/SIGTERM, then tears down in order.

#include <drogon/drogon.h>

#include <cstdio>
#include <string>
#include <vector>

#include "api/health.h"
#include "api/route_api.h"
#include "obs/metrics.h"
#include "service/route_service.h"
#include "config/config.h"
#include "store/db_pool.h"
#include "store/mysql.h"
#include "util/build_info.h"
#include "util/worker_pool.h"

namespace {

trantor::Logger::LogLevel to_drogon_level(const std::string& s) {
  if (s == "trace") return trantor::Logger::kTrace;
  if (s == "debug") return trantor::Logger::kDebug;
  if (s == "info") return trantor::Logger::kInfo;
  if (s == "error") return trantor::Logger::kError;
  return trantor::Logger::kWarn;
}

}  // namespace

int main(int argc, char** argv) {
  using namespace graphion;

  auto parsed = parse_config(std::vector<std::string>(argv, argv + argc));
  if (auto* exit = std::get_if<ParseExit>(&parsed)) {
    std::fprintf(exit->code == 0 ? stdout : stderr, "%s\n", exit->message.c_str());
    return exit->code;
  }
  const ServerConfig cfg = std::get<ServerConfig>(std::move(parsed));

  const auto& b = build_info();
  std::printf("graphion-server stage=%d build=%s sanitizer=%s compiler=%s\n", b.stage, b.build_type.c_str(),
              b.sanitizer.empty() ? "none" : b.sanitizer.c_str(), b.compiler.c_str());
  std::printf("config: %s\n", describe(cfg).c_str());
  std::fflush(stdout);

  mysql::library_init();  // before any thread touches libmysqlclient

  int rc = 0;
  {
    DbPool db(cfg.db, cfg.db_pool_size);
    try {
      db.prewarm(cfg.db_prewarm);
      std::printf("db: prewarmed %zu connection(s)\n", db.stats().total);
    } catch (const mysql::Error& e) {
      // Start anyway: /healthz stays up, /readyz reports not_ready until the DB is reachable.
      std::fprintf(stderr, "db: prewarm failed (%s); continuing, /readyz will report not_ready\n", e.what());
    }

    WorkerPool workers(cfg.workers, cfg.queue_capacity,
                       [](std::size_t) { mysql::ensure_thread_init(); });

    obs::Registry metrics;
    RouteServiceConfig scfg;
    scfg.granularity = cfg.adj_granularity == "node" ? AdjGranularity::Node : AdjGranularity::Block;
    scfg.block_shift = cfg.block_shift;
    scfg.adj_entries = cfg.adj_entries;
    scfg.impl = cfg.adj_cache == "global" ? AdjCacheImpl::Global : cfg.adj_cache == "sharded" ? AdjCacheImpl::Sharded : AdjCacheImpl::Qsbr;
    scfg.qsbr_retire_budget_bytes = cfg.qsbr_retire_budget_mb << 20;
    scfg.shards = cfg.adj_shards;
    scfg.sampled_promotion = cfg.sampled_promotion;
    scfg.promote_gap_ticks = cfg.promote_gap_ticks;
    scfg.coalesce_misses = cfg.coalesce_misses;
    scfg.route_entries = cfg.route_entries;
    scfg.route_cache = cfg.route_cache;
    scfg.epoch_checked_fills = cfg.epoch_checked_fills;
    scfg.db_acquire_timeout_ms = cfg.db_acquire_timeout_ms;
    scfg.tail_interval = std::chrono::milliseconds(cfg.tail_interval_ms);
    RouteService service(db, scfg, metrics);
    try {
      service.init();
      std::printf("graph: %u nodes, %u edges (from graph_meta)\n", service.node_count(), service.meta().edge_count);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "cannot read the graph from MySQL: %s\n", e.what());
      return 2;  // routing without a graph is meaningless: fail fast
    }
    metrics.gauge_fn("graphion_worker_queue_depth", "Tasks waiting for a worker",
                     [&workers] { return static_cast<double>(workers.stats().queued); });
    metrics.counter_fn("graphion_worker_rejected_total", "Tasks rejected because the queue was full",
                       [&workers] { return static_cast<double>(workers.stats().rejected); });
    metrics.gauge_fn("graphion_db_pool_connections", "MySQL connections open",
                     [&db] { return static_cast<double>(db.stats().total); });
    metrics.counter_fn("graphion_db_pool_waits_total", "Acquires that had to wait for a connection",
                       [&db] { return static_cast<double>(db.stats().waits); });

    // Readiness also requires a live changelog tailer (stage 8): a server that cannot see updates
    // must not take traffic, because it would serve routes on an outdated graph without bound.
    AppContext ctx{cfg, db, workers, [&service, &cfg]() -> std::string {
                     const double age = service.tailer_last_poll_age_seconds();
                     if (age * 1000.0 > cfg.ready_max_tailer_age_ms)
                       return "changelog tailer has not polled for " + std::to_string(age) + " s";
                     return {};
                   }};
    register_health_routes(ctx);
    RouteApiContext rctx{cfg, service, workers, metrics};
    register_route_routes(rctx);

    drogon::app()
        .setLogLevel(to_drogon_level(cfg.log_level))
        .addListener(cfg.listen_host, static_cast<uint16_t>(cfg.port))
        .setThreadNum(cfg.io_threads)
        .setIdleConnectionTimeout(60)
        .setKeepaliveRequestsNumber(0);  // 0 = unlimited requests per keep-alive connection

    std::printf("listening on %s:%u\n", cfg.listen_host.c_str(), cfg.port);
    std::fflush(stdout);
    drogon::app().run();  // returns after SIGINT/SIGTERM (Drogon installs the handlers)

    // Shutdown order matters: workers may hold DB leases, so drain workers before the pool dies.
    workers.shutdown();
    std::printf("shutdown complete\n");
  }  // DbPool destroyed here: closes connections
  mysql::library_end();
  return rc;
}
