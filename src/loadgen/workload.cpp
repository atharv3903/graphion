#include "loadgen/workload.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <tuple>

#include "loadgen/http.h"

namespace graphion::loadgen {

std::vector<double> Workload::zipf_cdf(std::size_t n, double s) {
  // n == 0 would make cdf.back() undefined behaviour (GCC -O2 -Wnull-dereference found this path).
  if (n == 0) throw std::invalid_argument("zipf pool must contain at least 1 pair");
  std::vector<double> cdf(n);
  double acc = 0;
  for (std::size_t r = 1; r <= n; ++r) {
    acc += 1.0 / std::pow(static_cast<double>(r), s);
    cdf[r - 1] = acc;
  }
  for (auto& c : cdf) c /= acc;
  cdf.back() = 1.0;
  return cdf;
}

Workload::Workload(const WorkloadConfig& cfg, unsigned stream) : cfg_(cfg), rng_(cfg.seed * 1000003ULL + stream) {
  if (cfg_.nodes < 2) throw std::invalid_argument("workload needs at least 2 nodes");
  if (cfg_.kind == WorkloadConfig::Kind::Zipf) {
    std::mt19937_64 pool_rng(cfg_.pool_seed);  // same pool in every thread and every run with this pool_seed
    std::uniform_int_distribution<std::uint32_t> node(0, cfg_.nodes - 1);
    while (pool_.size() < cfg_.pool) {
      const auto s = node(pool_rng), t = node(pool_rng);
      if (s != t) pool_.emplace_back(s, t);
    }
    cdf_ = zipf_cdf(cfg_.pool, cfg_.zipf_s);
  }
}

std::size_t Workload::zipf_rank() {
  const double u = std::uniform_real_distribution<double>(0.0, 1.0)(rng_);
  return static_cast<std::size_t>(std::lower_bound(cdf_.begin(), cdf_.end(), u) - cdf_.begin());
}

Request Workload::next() {
  if (cfg_.update_fraction > 0 && std::uniform_real_distribution<double>(0.0, 1.0)(rng_) < cfg_.update_fraction) {
    const auto edge = std::uniform_int_distribution<std::uint32_t>(0, cfg_.edges - 1)(rng_);
    const auto speed = std::uniform_int_distribution<std::uint32_t>(10, 60)(rng_);
    return {Op::Update, build_post_json(cfg_.host, "/v1/edges/" + std::to_string(edge),
                                        "{\"speed_kmph\":" + std::to_string(speed) + "}")};
  }
  std::uint32_t s, t;
  if (cfg_.kind == WorkloadConfig::Kind::Zipf) {
    std::tie(s, t) = pool_[zipf_rank()];
  } else {
    std::uniform_int_distribution<std::uint32_t> node(0, cfg_.nodes - 1);
    do {
      s = node(rng_);
      t = node(rng_);
    } while (s == t);
  }
  return {Op::Route, build_get(cfg_.host, "/v1/route?src=" + std::to_string(s) + "&dst=" + std::to_string(t))};
}

}  // namespace graphion::loadgen
