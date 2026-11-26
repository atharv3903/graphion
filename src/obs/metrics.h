#pragma once
// Minimal Prometheus metrics: counters, gauges, histograms and the text exposition format (v0.0.4).
//
// Hot-path cost: one relaxed atomic add per counter increment / histogram observation. Relaxed is
// enough because a metric is a statistic: nothing else is ordered against it, and the scrape only
// needs each value to be eventually exact (it is, since atomic RMW operations never lose updates).
//
// Contention note: a counter incremented by many threads on every request is one cache line written
// by all cores (the same effect measured on the pool mutex in stage 1). Fine at our rates; the fix,
// if it ever shows up in profiles, is per-thread shards summed at scrape time.
//
// Registration (startup) takes a mutex; recording never does. Metric objects live as long as the
// Registry and are never moved, so callers keep plain references.

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace graphion::obs {

class Counter {
 public:
  void inc(std::uint64_t d = 1) noexcept { v_.fetch_add(d, std::memory_order_relaxed); }
  std::uint64_t value() const noexcept { return v_.load(std::memory_order_relaxed); }

 private:
  std::atomic<std::uint64_t> v_{0};
};

class Gauge {
 public:
  void set(double v) noexcept { v_.store(v, std::memory_order_relaxed); }
  void add(double d) noexcept { v_.fetch_add(d, std::memory_order_relaxed); }
  double value() const noexcept { return v_.load(std::memory_order_relaxed); }

 private:
  std::atomic<double> v_{0};
};

// Fixed buckets with upper bounds `bounds` (ascending) plus +Inf. Bucket counts are stored
// non-cumulatively and summed when rendering (Prometheus buckets are cumulative).
class Histogram {
 public:
  explicit Histogram(std::vector<double> bounds);
  void observe(double v) noexcept;
  struct Snapshot {
    std::vector<double> bounds;
    std::vector<std::uint64_t> cumulative;  // size bounds+1, last = count (+Inf)
    double sum = 0;
    std::uint64_t count = 0;
  };
  Snapshot snapshot() const;

 private:
  std::vector<double> bounds_;
  std::unique_ptr<std::atomic<std::uint64_t>[]> buckets_;
  std::atomic<double> sum_{0};
};

// Common bucket layouts.
std::vector<double> latency_buckets_seconds();  // 50 µs .. 10 s, roughly ×2 steps
std::vector<double> exponential_buckets(double start, double factor, int count);

class Registry {
 public:
  // `labels` is the rendered label set without braces, e.g. R"(result="hit")"; empty for none.
  // Several series of one family share name/help/type and differ by labels.
  Counter& counter(const std::string& name, const std::string& help, const std::string& labels = "");
  Gauge& gauge(const std::string& name, const std::string& help, const std::string& labels = "");
  Histogram& histogram(const std::string& name, const std::string& help, std::vector<double> bounds,
                       const std::string& labels = "");
  // Values computed at scrape time (e.g. counters kept inside a cache's own stats).
  void counter_fn(const std::string& name, const std::string& help, std::function<double()> fn,
                  const std::string& labels = "");
  void gauge_fn(const std::string& name, const std::string& help, std::function<double()> fn,
                const std::string& labels = "");

  std::string render() const;  // Prometheus text format

  static std::string label(const std::string& key, const std::string& value);  // key="escaped value"

 private:
  enum class Type { Counter, Gauge, Histogram };
  struct Series {
    std::string labels;
    std::unique_ptr<Counter> counter;
    std::unique_ptr<Gauge> gauge;
    std::unique_ptr<Histogram> histogram;
    std::function<double()> fn;
  };
  struct Family {
    std::string name, help;
    Type type;
    std::vector<Series> series;
  };
  Family& family(const std::string& name, const std::string& help, Type type);  // caller holds mu_

  mutable std::mutex mu_;
  std::vector<std::unique_ptr<Family>> families_;  // registration order = render order
};

}  // namespace graphion::obs
