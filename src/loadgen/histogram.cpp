#include "loadgen/histogram.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>

namespace graphion::loadgen {

// Layout (sub_bits = s, S = 2^s, H = S/2):
//   v <  S          index = v                                  (exact)
//   v >= S, msb = b  shift = b - (s - 1); index = H*shift + (v >> shift)
// (v >> shift) has its top bit at position s-1, i.e. lies in [H, S), so consecutive octaves occupy
// consecutive runs of H indices and the mapping is monotone.

Histogram::Histogram(unsigned precision_bits) : sub_bits_(precision_bits), sub_count_(1ull << precision_bits) {
  if (precision_bits < 2 || precision_bits > 16) throw std::invalid_argument("precision_bits must be in 2..16");
  counts_.assign(index_of(UINT64_MAX) + 1, 0);
}

std::size_t Histogram::index_of(std::uint64_t v) const {
  if (v < sub_count_) return static_cast<std::size_t>(v);
  const unsigned b = 63u - static_cast<unsigned>(std::countl_zero(v));
  const unsigned shift = b - (sub_bits_ - 1);
  return static_cast<std::size_t>((sub_count_ / 2) * shift + (v >> shift));
}

std::uint64_t Histogram::lowest_in(std::size_t index) const {
  if (index < sub_count_) return index;
  const std::uint64_t half = sub_count_ / 2;
  const std::uint64_t shift = (index - half) / half;          // index = half*shift + top, top in [half, 2*half)
  const std::uint64_t top = index - half * shift;
  return top << shift;
}

std::uint64_t Histogram::highest_in(std::size_t index) const {
  if (index < sub_count_) return index;
  const std::uint64_t half = sub_count_ / 2;
  const std::uint64_t shift = (index - half) / half;
  return lowest_in(index) + ((1ull << shift) - 1);
}

void Histogram::record(std::uint64_t v) {
  ++counts_[index_of(v)];
  ++count_;
  sum_ += v;
  min_ = std::min(min_, v);
  max_ = std::max(max_, v);
}

void Histogram::merge(const Histogram& o) {
  if (o.sub_bits_ != sub_bits_) throw std::invalid_argument("histogram precision mismatch");
  for (std::size_t i = 0; i < counts_.size(); ++i) counts_[i] += o.counts_[i];
  count_ += o.count_;
  sum_ += o.sum_;
  min_ = std::min(min_, o.min_);
  max_ = std::max(max_, o.max_);
}

void Histogram::reset() {
  std::fill(counts_.begin(), counts_.end(), 0);
  count_ = sum_ = max_ = 0;
  min_ = UINT64_MAX;
}

std::uint64_t Histogram::percentile(double p) const {
  if (count_ == 0) return 0;
  if (p >= 100.0) return max_;
  const auto rank = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::ceil(p / 100.0 * static_cast<double>(count_))));
  std::uint64_t acc = 0;
  for (std::size_t i = 0; i < counts_.size(); ++i) {
    acc += counts_[i];
    if (acc >= rank) return std::min(highest_in(i), max_);
  }
  return max_;
}

}  // namespace graphion::loadgen
