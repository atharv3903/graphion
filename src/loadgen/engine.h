#pragma once
// The load-generation engine: T threads, each with its own epoll instance and a set of persistent
// keep-alive connections (one request in flight per connection, no pipelining).
//
// OPEN loop (default): each thread follows a precomputed arrival schedule (constant spacing or
// Poisson, i.e. exponential gaps) for its share of the target rate. A request is sent at its
// scheduled time on any idle connection; if none is idle it waits in a client-side backlog.
// Latency is measured from the SCHEDULED time, not from when it was actually sent. That is the
// coordinated-omission correction: if the server stalls, requests that "should have been sent"
// during the stall still count the stall in their latency, as a real user arriving then would see.
// The time from actual send to response ("service time") is recorded separately, to show the
// difference.
//
// CLOSED loop: each connection sends its next request as soon as the previous response arrives
// (optionally after a think time) — how v1's generators and wrk work. Throughput adapts to the server,
// and stalls hide themselves: a stalled connection simply stops issuing requests.
//
// Warm-up requests (scheduled before the measurement window) are sent but not recorded.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "loadgen/histogram.h"
#include "loadgen/workload.h"

namespace graphion::loadgen {

struct EngineConfig {
  std::string host = "127.0.0.1";
  std::uint16_t port = 8080;
  enum class Mode { Open, Closed } mode = Mode::Open;
  double rate = 100;                 // open: total requests per second across all threads
  enum class Arrival { Constant, Poisson } arrival = Arrival::Poisson;
  unsigned threads = 4;
  unsigned conns_per_thread = 32;
  double think_ms = 0;               // closed: pause between a response and the next request
  double warmup_s = 2;
  double duration_s = 10;
  double timeout_s = 30;             // a request outstanding longer than this counts as a timeout
  std::size_t max_backlog = 500000;  // per thread; beyond this, scheduled requests are dropped (reported)
  WorkloadConfig workload;
};

struct OpStats {
  Histogram response{8};  // completion - scheduled time  (what a user experiences; CO-corrected)
  Histogram service{8};   // completion - actual send time (what closed-loop tools report)
  std::uint64_t ok = 0, http_4xx = 0, http_5xx = 0;
};

struct SecondStats {
  std::uint64_t completed = 0, errors = 0;
  Histogram response{6};
};

struct EngineResult {
  double duration_s = 0;
  std::uint64_t scheduled = 0;        // measured requests scheduled (open) / issued (closed)
  std::uint64_t completed = 0;        // measured requests with a response
  std::uint64_t conn_errors = 0, parse_errors = 0, timeouts = 0, backlog_dropped = 0, unfinished = 0;
  std::uint64_t route_cache_hits = 0; // responses with "cache":"route_hit"
  std::uint64_t reconnects = 0;
  OpStats ops[kOps];
  std::vector<std::unique_ptr<SecondStats>> timeline;  // by completion second within the window

  void merge(EngineResult&& other);
};

EngineResult run_engine(const EngineConfig& cfg);

}  // namespace graphion::loadgen
