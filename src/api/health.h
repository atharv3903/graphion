#pragma once
// Health and introspection endpoints.
//   GET /healthz  liveness: the process is up and its event loop answers. No dependencies touched.
//   GET /readyz   readiness: a worker could borrow a DB connection and ping MySQL within the timeout.
//   GET /version  build information.
//   GET /debug/pools  DB pool and worker pool counters (JSON).
// Liveness and readiness are separate on purpose: a dead database should make the instance
// "not ready" (stop sending it traffic) without making it "not alive" (do not restart it).

#include <functional>
#include <string>

#include "config/config.h"
#include "store/db_pool.h"
#include "util/worker_pool.h"

namespace graphion {

struct AppContext {
  const ServerConfig& cfg;
  DbPool& db;
  WorkerPool& workers;
  // Stage 8: extra readiness condition (changelog tailer alive). Returns a reason, or "" if ready.
  std::function<std::string()> not_ready_reason = {};
};

void register_health_routes(AppContext& ctx);

}  // namespace graphion
