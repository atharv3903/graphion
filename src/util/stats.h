#pragma once
// Latency summaries. Percentiles use the nearest-rank definition:
//   p-th percentile = the smallest sample x such that at least p% of samples are <= x.
// (Used for small exact sample sets in tools/tests; the load generator in stage 4 uses HDR histograms.)

#include <cstdint>
#include <string>
#include <vector>

namespace graphion {

struct LatencySummary {
  std::size_t count = 0;
  double min = 0, mean = 0, p50 = 0, p90 = 0, p99 = 0, p999 = 0, max = 0;
};

// `samples` is taken by value and sorted.
LatencySummary summarize(std::vector<double> samples);

// Nearest-rank percentile on an already-sorted vector. p in [0, 100]. Empty input -> 0.
double percentile_sorted(const std::vector<double>& sorted, double p);

// One-line JSON object, e.g. {"count":100,"min":1.0,...}
std::string to_json(const LatencySummary& s);

}  // namespace graphion
