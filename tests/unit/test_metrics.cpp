#include "obs/metrics.h"

#include <gtest/gtest.h>

#include <sstream>
#include <thread>
#include <vector>

using namespace graphion::obs;

namespace {
bool has_line(const std::string& text, const std::string& line) {
  std::istringstream in(text);
  for (std::string l; std::getline(in, l);)
    if (l == line) return true;
  return false;
}
}  // namespace

TEST(Metrics, CounterAndGaugeRender) {
  Registry r;
  auto& hits = r.counter("cache_total", "Cache lookups", Registry::label("result", "hit"));
  auto& miss = r.counter("cache_total", "Cache lookups", Registry::label("result", "miss"));
  auto& g = r.gauge("queue_depth", "Queued tasks");
  hits.inc(3);
  miss.inc();
  g.set(2.5);
  const auto out = r.render();
  EXPECT_TRUE(has_line(out, "# HELP cache_total Cache lookups"));
  EXPECT_TRUE(has_line(out, "# TYPE cache_total counter"));
  EXPECT_TRUE(has_line(out, "cache_total{result=\"hit\"} 3"));
  EXPECT_TRUE(has_line(out, "cache_total{result=\"miss\"} 1"));
  EXPECT_TRUE(has_line(out, "# TYPE queue_depth gauge"));
  EXPECT_TRUE(has_line(out, "queue_depth 2.5"));
  // One HELP/TYPE header per family, not per series.
  EXPECT_EQ(out.find("# TYPE cache_total"), out.rfind("# TYPE cache_total"));
}

TEST(Metrics, HistogramBucketsAreCumulative) {
  Registry r;
  auto& h = r.histogram("lat_seconds", "Latency", {0.001, 0.01, 0.1});
  h.observe(0.0005);  // <= 0.001
  h.observe(0.001);   // == bound counts in that bucket ("le")
  h.observe(0.05);    // <= 0.1
  h.observe(3);       // +Inf
  const auto out = r.render();
  EXPECT_TRUE(has_line(out, "lat_seconds_bucket{le=\"0.001\"} 2"));
  EXPECT_TRUE(has_line(out, "lat_seconds_bucket{le=\"0.01\"} 2"));
  EXPECT_TRUE(has_line(out, "lat_seconds_bucket{le=\"0.1\"} 3"));
  EXPECT_TRUE(has_line(out, "lat_seconds_bucket{le=\"+Inf\"} 4"));
  EXPECT_TRUE(has_line(out, "lat_seconds_count 4"));
  // The sum is a double accumulated in observation order: compare numerically, not as text.
  const auto pos = out.find("lat_seconds_sum ");
  ASSERT_NE(pos, std::string::npos);
  EXPECT_NEAR(std::stod(out.substr(pos + 16)), 3.0515, 1e-12);
}

TEST(Metrics, CallbackSeriesAndEscaping) {
  Registry r;
  int calls = 0;
  r.gauge_fn("computed", "Line one\nline two \\ end", [&calls] { return static_cast<double>(++calls); });
  const auto out = r.render();
  EXPECT_TRUE(has_line(out, "# HELP computed Line one\\nline two \\\\ end"));
  EXPECT_TRUE(has_line(out, "computed 1"));
  EXPECT_EQ(Registry::label("k", "a\"b"), "k=\"a\\\"b\"");
}

TEST(Metrics, RejectsBadNamesAndTypeConflicts) {
  Registry r;
  EXPECT_THROW(r.counter("1bad", "x"), std::invalid_argument);
  EXPECT_THROW(r.counter("has-dash", "x"), std::invalid_argument);
  r.counter("dup", "x");
  EXPECT_THROW(r.gauge("dup", "x"), std::invalid_argument);
}

TEST(Metrics, ConcurrentIncrementsAreExact) {
  Registry r;
  auto& c = r.counter("n_total", "n");
  auto& h = r.histogram("h", "h", {1, 2});
  std::vector<std::thread> ts;
  for (int t = 0; t < 8; ++t)
    ts.emplace_back([&] {
      for (int i = 0; i < 100000; ++i) {
        c.inc();
        h.observe(1.5);
      }
    });
  for (auto& t : ts) t.join();
  EXPECT_EQ(c.value(), 800000u);
  EXPECT_EQ(h.snapshot().count, 800000u);
}
