// loadgen: HTTP load generator for graphion-server.
//
//   loadgen --mode open   --rate 200 --duration 30                     fixed-rate (Poisson) load
//   loadgen --mode closed --conns 8 --threads 1 --duration 30          closed loop (like wrk / v1)
//   loadgen --mode step   --rates 50,100,200,400 --duration 20         throughput-latency curve
//   loadgen --mode search --slo-p99-ms 50 --lo 10 --hi 2000            highest rate with p99 <= SLO
// Workload: --workload uniform|zipf [--pool K --pool-seed P --zipf-s S] [--updates 0.01] [--seed N]
//           (--pool-seed fixes which pairs exist; --seed only the request order; step and search
//            modes use seed + step index so no step replays an earlier step's pairs)
// Output: JSON (stdout or --out), one object per run; a compact table on stderr.
//
// Before and after each run it scrapes the server's /metrics and reports the server-side deltas
// (DB adjacency queries, routes computed, route-cache hits, updates), so "DB queries per 1,000
// routes" comes from the server's own counters, not from the client's guess.

#include <CLI/CLI.hpp>
#include <fmt/format.h>

#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "loadgen/engine.h"
#include "loadgen/http.h"

using namespace graphion::loadgen;

namespace {

std::map<std::string, double> scrape(const EngineConfig& c) {
  std::map<std::string, double> m;
  const auto r = blocking_get(c.host, c.port, "/metrics");
  std::istringstream in(r.body);
  for (std::string line; std::getline(in, line);) {
    if (line.empty() || line[0] == '#') continue;
    const auto sp = line.rfind(' ');
    if (sp == std::string::npos) continue;
    try {
      m[line.substr(0, sp)] = std::stod(line.substr(sp + 1));
    } catch (...) {
    }
  }
  return m;
}

std::uint32_t json_uint(const std::string& body, const std::string& key) {
  const std::string needle = "\"" + key + "\":";
  const auto pos = body.find(needle);
  if (pos == std::string::npos) throw std::runtime_error("field " + key + " missing in /v1/graph");
  return static_cast<std::uint32_t>(std::stoul(body.substr(pos + needle.size())));
}

std::string lat_json(const Histogram& h) {
  auto us = [&](double p) { return static_cast<double>(h.percentile(p)) / 1000.0; };
  return fmt::format(R"({{"count":{},"mean":{:.1f},"p50":{:.1f},"p90":{:.1f},"p95":{:.1f},"p99":{:.1f},"p999":{:.1f},"max":{:.1f}}})",
                     h.count(), h.mean() / 1000.0, us(50), us(90), us(95), us(99), us(99.9), static_cast<double>(h.max()) / 1000.0);
}

struct RunReport {
  std::string json;
  double target = 0, achieved = 0, p50_ms = 0, p99_ms = 0, err_ratio = 0;
};

RunReport run_one(const EngineConfig& c, bool timeline) {
  const auto before = scrape(c);
  const EngineResult r = run_engine(c);
  const auto after = scrape(c);
  auto delta = [&](const std::string& k) {
    auto a = after.find(k), b = before.find(k);
    return (a == after.end() ? 0.0 : a->second) - (b == before.end() ? 0.0 : b->second);
  };
  const double db_q = delta("graphion_db_adj_queries_total");
  const double computed = delta(R"(graphion_route_requests_total{result="computed"})");
  const double hits = delta(R"(graphion_route_requests_total{result="cache_hit"})");
  const double updates = delta("graphion_edge_updates_total");
  const double routes_srv = computed + hits;

  const auto& rt = r.ops[static_cast<int>(Op::Route)];
  const auto& up = r.ops[static_cast<int>(Op::Update)];
  const std::uint64_t errors = r.conn_errors + r.parse_errors + r.timeouts + r.backlog_dropped + r.unfinished +
                               rt.http_4xx + rt.http_5xx + up.http_4xx + up.http_5xx;
  RunReport rep;
  rep.target = c.mode == EngineConfig::Mode::Open ? c.rate : 0;
  rep.achieved = static_cast<double>(r.completed) / c.duration_s;
  rep.p50_ms = static_cast<double>(rt.response.percentile(50)) / 1e6;
  rep.p99_ms = static_cast<double>(rt.response.percentile(99)) / 1e6;
  rep.err_ratio = r.scheduled ? static_cast<double>(errors) / static_cast<double>(r.scheduled) : 0;

  std::string tl;
  if (timeline) {
    tl = R"(,"timeline":[)";
    for (std::size_t s = 0; s < r.timeline.size(); ++s) {
      if (s) tl += ",";
      if (!r.timeline[s]) {
        tl += fmt::format(R"({{"s":{},"completed":0}})", s);
        continue;
      }
      const auto& ss = *r.timeline[s];
      tl += fmt::format(R"({{"s":{},"completed":{},"errors":{},"p50_ms":{:.2f},"p99_ms":{:.2f}}})", s, ss.completed, ss.errors,
                        static_cast<double>(ss.response.percentile(50)) / 1e6, static_cast<double>(ss.response.percentile(99)) / 1e6);
    }
    tl += "]";
  }

  const char* kind = c.workload.kind == WorkloadConfig::Kind::Zipf ? "zipf" : "uniform";
  rep.json = fmt::format(
      R"({{"mode":"{}","arrival":"{}","target_rate":{},"threads":{},"connections":{},"warmup_s":{},"duration_s":{},)"
      R"("workload":{{"kind":"{}","pool":{},"pool_seed":{},"zipf_s":{},"update_fraction":{},"seed":{}}},)"
      R"("scheduled":{},"completed":{},"achieved_rate":{:.1f},)"
      R"("errors":{{"total":{},"conn":{},"parse":{},"timeout":{},"backlog_dropped":{},"unfinished":{},"route_4xx":{},"route_5xx":{},"update_4xx":{},"update_5xx":{}}},)"
      R"("route":{{"ok":{},"response_us":{},"service_us":{}}},)"
      R"("update":{{"ok":{},"response_us":{}}},)"
      R"("client_route_cache_hit_ratio":{:.4f},)"
      R"("server":{{"db_adj_queries":{},"routes_computed":{},"route_cache_hits":{},"updates":{},"db_queries_per_1k_routes":{:.1f}}}{}}})",
      c.mode == EngineConfig::Mode::Open ? "open" : "closed",
      c.arrival == EngineConfig::Arrival::Poisson ? "poisson" : "constant", rep.target, c.threads,
      c.threads * c.conns_per_thread, c.warmup_s, c.duration_s, kind, c.workload.pool, c.workload.pool_seed, c.workload.zipf_s,
      c.workload.update_fraction, c.workload.seed, r.scheduled, r.completed, rep.achieved, errors, r.conn_errors,
      r.parse_errors, r.timeouts, r.backlog_dropped, r.unfinished, rt.http_4xx, rt.http_5xx, up.http_4xx, up.http_5xx,
      rt.ok, lat_json(rt.response), lat_json(rt.service), up.ok, lat_json(up.response),
      rt.response.count() ? static_cast<double>(r.route_cache_hits) / static_cast<double>(rt.response.count()) : 0.0,
      db_q, computed, hits, updates, routes_srv > 0 ? 1000.0 * db_q / routes_srv : 0.0, tl);

  std::fprintf(stderr, "  %-6s target=%8.1f/s achieved=%8.1f/s  p50=%9.2f ms  p99=%9.2f ms  errors=%.2f%%  db_q/1k=%.0f\n",
               c.mode == EngineConfig::Mode::Open ? "open" : "closed", rep.target, rep.achieved, rep.p50_ms, rep.p99_ms,
               100 * rep.err_ratio, routes_srv > 0 ? 1000.0 * db_q / routes_srv : 0.0);
  return rep;
}

std::vector<double> parse_rates(const std::string& s) {
  std::vector<double> v;
  std::stringstream ss(s);
  for (std::string tok; std::getline(ss, tok, ',');) v.push_back(std::stod(tok));
  return v;
}

}  // namespace

int main(int argc, char** argv) {
  EngineConfig c;
  std::string mode = "open", arrival = "poisson", workload = "uniform", rates, out;
  double slo_p99_ms = 50, lo = 10, hi = 1000;
  int search_iters = 7;
  bool timeline = false;
  unsigned port = 8080;

  CLI::App app{"loadgen: open/closed-loop HTTP load generator for graphion"};
  app.add_option("--host", c.host, "Server IPv4 address");
  app.add_option("--port", port, "Server port");
  app.add_option("--mode", mode, "open|closed|step|search")->check(CLI::IsMember({"open", "closed", "step", "search"}));
  app.add_option("--rate", c.rate, "Open loop: total requests per second");
  app.add_option("--rates", rates, "Step mode: comma-separated rates");
  app.add_option("--arrival", arrival, "poisson|constant")->check(CLI::IsMember({"poisson", "constant"}));
  app.add_option("--threads", c.threads, "Client threads (one epoll loop each)");
  app.add_option("--conns", c.conns_per_thread, "Connections per thread");
  app.add_option("--think-ms", c.think_ms, "Closed loop think time");
  app.add_option("--warmup", c.warmup_s, "Warm-up seconds (sent, not recorded)");
  app.add_option("--duration", c.duration_s, "Measured seconds");
  app.add_option("--timeout", c.timeout_s, "Per-request timeout seconds");
  app.add_option("--workload", workload, "uniform|zipf")->check(CLI::IsMember({"uniform", "zipf"}));
  app.add_option("--pool", c.workload.pool, "Zipf: distinct (src,dst) pairs")->check(CLI::PositiveNumber);
  app.add_option("--zipf-s", c.workload.zipf_s, "Zipf exponent");
  app.add_option("--updates", c.workload.update_fraction, "Fraction of requests that are edge updates");
  app.add_option("--seed", c.workload.seed, "Request-stream seed (step/search add the step index)");
  app.add_option("--pool-seed", c.workload.pool_seed, "Zipf: seed that defines the pool of pairs");
  app.add_option("--slo-p99-ms", slo_p99_ms, "Search mode: p99 target");
  app.add_option("--lo", lo, "Search mode: lowest rate");
  app.add_option("--hi", hi, "Search mode: highest rate");
  app.add_option("--search-iters", search_iters, "Search mode: bisection steps");
  app.add_flag("--timeline", timeline, "Include per-second timeline in the JSON");
  app.add_option("--out", out, "Write JSON here instead of stdout");
  CLI11_PARSE(app, argc, argv);

  c.port = static_cast<std::uint16_t>(port);
  c.arrival = arrival == "constant" ? EngineConfig::Arrival::Constant : EngineConfig::Arrival::Poisson;
  c.workload.kind = workload == "zipf" ? WorkloadConfig::Kind::Zipf : WorkloadConfig::Kind::Uniform;
  c.workload.host = c.host;

  try {
    const auto g = blocking_get(c.host, c.port, "/v1/graph");
    c.workload.nodes = json_uint(g.body, "nodes");
    c.workload.edges = json_uint(g.body, "edges");

    std::vector<std::string> results;
    if (mode == "open" || mode == "closed") {
      c.mode = mode == "open" ? EngineConfig::Mode::Open : EngineConfig::Mode::Closed;
      results.push_back(run_one(c, timeline).json);
    } else if (mode == "step") {
      // Each step gets its own request stream (seed + step index). With one seed for all steps, step k
      // replayed the pairs of steps 1..k-1, which were already in the route cache (found in stage 4).
      c.mode = EngineConfig::Mode::Open;
      const auto base_seed = c.workload.seed;
      std::uint64_t step = 0;
      for (double r : parse_rates(rates)) {
        c.rate = r;
        c.workload.seed = base_seed + step++;
        results.push_back(run_one(c, timeline).json);
      }
    } else {  // search: bisect on rate for the highest one meeting the SLO without errors
      c.mode = EngineConfig::Mode::Open;
      const auto base_seed = c.workload.seed;
      double good = 0;
      for (int i = 0; i < search_iters; ++i) {
        c.rate = (lo + hi) / 2;
        c.workload.seed = base_seed + static_cast<std::uint64_t>(i);
        const auto rep = run_one(c, false);
        results.push_back(rep.json);
        // Pass = p99 within the SLO and every scheduled request answered (errors include timeouts,
        // backlog drops and unfinished requests). No "achieved >= 95% of target" test: with Poisson
        // arrivals the offered count itself varies by a few percent, which made that test flaky.
        const bool ok = rep.p99_ms <= slo_p99_ms && rep.err_ratio == 0;
        (ok ? lo : hi) = c.rate;
        if (ok) good = c.rate;
      }
      std::fprintf(stderr, "highest rate meeting p99 <= %.1f ms: %.1f req/s\n", slo_p99_ms, good);
      results.push_back(fmt::format(R"({{"search_result":{{"slo_p99_ms":{},"max_rate":{:.1f}}}}})", slo_p99_ms, good));
    }

    std::string all = "[\n";
    for (std::size_t i = 0; i < results.size(); ++i) all += results[i] + (i + 1 < results.size() ? ",\n" : "\n");
    all += "]\n";
    if (out.empty()) {
      std::fputs(all.c_str(), stdout);
    } else {
      std::ofstream(out) << all;
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "loadgen: %s\n", e.what());
    return 1;
  }
  return 0;
}
