#include "obs/metrics.h"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace graphion::obs {

// ------------------------------------------------------------------ Histogram

Histogram::Histogram(std::vector<double> bounds) : bounds_(std::move(bounds)) {
  if (!std::is_sorted(bounds_.begin(), bounds_.end())) throw std::invalid_argument("histogram bounds must ascend");
  buckets_ = std::make_unique<std::atomic<std::uint64_t>[]>(bounds_.size() + 1);
  for (std::size_t i = 0; i <= bounds_.size(); ++i) buckets_[i].store(0, std::memory_order_relaxed);
}

void Histogram::observe(double v) noexcept {
  // First bucket whose upper bound is >= v ("le" = less than or equal); past the end = +Inf.
  const auto i = static_cast<std::size_t>(std::lower_bound(bounds_.begin(), bounds_.end(), v) - bounds_.begin());
  buckets_[i].fetch_add(1, std::memory_order_relaxed);
  sum_.fetch_add(v, std::memory_order_relaxed);
}

Histogram::Snapshot Histogram::snapshot() const {
  Snapshot s;
  s.bounds = bounds_;
  s.cumulative.resize(bounds_.size() + 1);
  std::uint64_t acc = 0;
  for (std::size_t i = 0; i <= bounds_.size(); ++i) {
    acc += buckets_[i].load(std::memory_order_relaxed);
    s.cumulative[i] = acc;
  }
  s.count = acc;
  s.sum = sum_.load(std::memory_order_relaxed);
  return s;
}

std::vector<double> exponential_buckets(double start, double factor, int count) {
  std::vector<double> b;
  double v = start;
  for (int i = 0; i < count; ++i, v *= factor) b.push_back(v);
  return b;
}

std::vector<double> latency_buckets_seconds() {
  return {0.00005, 0.0001, 0.00025, 0.0005, 0.001, 0.0025, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5, 5, 10};
}

// ------------------------------------------------------------------ Registry

namespace {
// Prometheus metric names: [a-zA-Z_:][a-zA-Z0-9_:]*  (checked by hand: std::regex is heavy and slow,
// and under GCC + AddressSanitizer its internals trip a false -Wmaybe-uninitialized).
void check_name(const std::string& name) {
  auto alpha = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == ':'; };
  bool ok = !name.empty() && alpha(name[0]);
  for (std::size_t i = 1; ok && i < name.size(); ++i) ok = alpha(name[i]) || (name[i] >= '0' && name[i] <= '9');
  if (!ok) throw std::invalid_argument("invalid metric name: " + name);
}

std::string escape(const std::string& s, bool quote) {
  std::string out;
  for (char c : s) {
    if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (quote && c == '"') out += "\\\"";
    else out += c;
  }
  return out;
}

std::string num(double v) {
  if (std::isinf(v)) return v > 0 ? "+Inf" : "-Inf";
  if (std::isnan(v)) return "NaN";
  if (v == std::floor(v) && std::fabs(v) < 1e15) return fmt::format("{}", static_cast<long long>(v));
  return fmt::format("{}", v);  // shortest round-trip representation
}

std::string with_labels(const std::string& name, const std::string& labels, const std::string& extra = "") {
  if (labels.empty() && extra.empty()) return name;
  if (labels.empty()) return name + "{" + extra + "}";
  if (extra.empty()) return name + "{" + labels + "}";
  return name + "{" + labels + "," + extra + "}";
}
}  // namespace

std::string Registry::label(const std::string& key, const std::string& value) {
  return key + "=\"" + escape(value, true) + "\"";
}

Registry::Family& Registry::family(const std::string& name, const std::string& help, Type type) {
  check_name(name);
  for (auto& f : families_) {
    if (f->name == name) {
      if (f->type != type) throw std::invalid_argument("metric re-registered with another type: " + name);
      return *f;
    }
  }
  families_.push_back(std::make_unique<Family>(Family{name, help, type, {}}));
  return *families_.back();
}

Counter& Registry::counter(const std::string& name, const std::string& help, const std::string& labels) {
  std::lock_guard lk(mu_);
  auto& f = family(name, help, Type::Counter);
  f.series.push_back(Series{labels, std::make_unique<Counter>(), nullptr, nullptr, {}});
  return *f.series.back().counter;
}

Gauge& Registry::gauge(const std::string& name, const std::string& help, const std::string& labels) {
  std::lock_guard lk(mu_);
  auto& f = family(name, help, Type::Gauge);
  f.series.push_back(Series{labels, nullptr, std::make_unique<Gauge>(), nullptr, {}});
  return *f.series.back().gauge;
}

Histogram& Registry::histogram(const std::string& name, const std::string& help, std::vector<double> bounds,
                               const std::string& labels) {
  std::lock_guard lk(mu_);
  auto& f = family(name, help, Type::Histogram);
  f.series.push_back(Series{labels, nullptr, nullptr, std::make_unique<Histogram>(std::move(bounds)), {}});
  return *f.series.back().histogram;
}

void Registry::counter_fn(const std::string& name, const std::string& help, std::function<double()> fn,
                          const std::string& labels) {
  std::lock_guard lk(mu_);
  family(name, help, Type::Counter).series.push_back(Series{labels, nullptr, nullptr, nullptr, std::move(fn)});
}

void Registry::gauge_fn(const std::string& name, const std::string& help, std::function<double()> fn,
                        const std::string& labels) {
  std::lock_guard lk(mu_);
  family(name, help, Type::Gauge).series.push_back(Series{labels, nullptr, nullptr, nullptr, std::move(fn)});
}

std::string Registry::render() const {
  std::lock_guard lk(mu_);
  std::string out;
  out.reserve(8192);
  for (const auto& f : families_) {
    const char* type = f->type == Type::Counter ? "counter" : f->type == Type::Gauge ? "gauge" : "histogram";
    out += fmt::format("# HELP {} {}\n# TYPE {} {}\n", f->name, escape(f->help, false), f->name, type);
    for (const auto& s : f->series) {
      if (s.fn) {
        out += with_labels(f->name, s.labels) + " " + num(s.fn()) + "\n";
      } else if (s.counter) {
        out += with_labels(f->name, s.labels) + " " + num(static_cast<double>(s.counter->value())) + "\n";
      } else if (s.gauge) {
        out += with_labels(f->name, s.labels) + " " + num(s.gauge->value()) + "\n";
      } else {
        const auto snap = s.histogram->snapshot();
        for (std::size_t i = 0; i < snap.bounds.size(); ++i) {
          out += with_labels(f->name + "_bucket", s.labels, "le=\"" + num(snap.bounds[i]) + "\"") + " " +
                 num(static_cast<double>(snap.cumulative[i])) + "\n";
        }
        out += with_labels(f->name + "_bucket", s.labels, "le=\"+Inf\"") + " " +
               num(static_cast<double>(snap.count)) + "\n";
        out += with_labels(f->name + "_sum", s.labels) + " " + num(snap.sum) + "\n";
        out += with_labels(f->name + "_count", s.labels) + " " + num(static_cast<double>(snap.count)) + "\n";
      }
    }
  }
  return out;
}

}  // namespace graphion::obs
