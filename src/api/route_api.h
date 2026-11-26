#pragma once
// Routing API.
//   GET  /v1/route?src=<node>&dst=<node>          (or src_osm=&dst_osm= with OpenStreetMap node ids)
//   GET  /route?src=&dst=                          v1-compatible alias
//   POST /v1/edges/<edge_id>   {"speed_kmph": N} and/or {"closed": true|false}
//   GET  /v1/graph                                 graph metadata
//   GET  /metrics                                  Prometheus text format
//   POST /debug/cache/clear                        only with --enable-debug (benchmarks need cold caches)
//
// Threading: a route-cache hit is answered on the event-loop thread (microseconds, no I/O).
// Everything that may touch MySQL runs on a worker thread; a full worker queue answers 503 at once.

#include "config/config.h"
#include "obs/metrics.h"
#include "service/route_service.h"
#include "util/worker_pool.h"

namespace graphion {

struct RouteApiContext {
  const ServerConfig& cfg;
  RouteService& service;
  WorkerPool& workers;
  obs::Registry& metrics;
};

void register_route_routes(RouteApiContext& ctx);

}  // namespace graphion
