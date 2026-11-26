#pragma once
// Log-linear latency histogram (the idea behind HdrHistogram, written here to be explainable).
//
// Values are non-negative integers (nanoseconds). Each power-of-two range [2^b, 2^(b+1)) is split
// into 2^(precision_bits-1) equal sub-buckets, so the relative error of any recorded value is at most
// 2^-(precision_bits-1): precision_bits = 8 -> 128 sub-buckets per octave -> <= 0.8% error, at a fixed
// 7,424 counters (58 KB) covering the whole uint64 range; precision 6 -> <= 3.2% error, 1,920 counters
// (15 KB, used for per-second timelines). Recording is O(1) (one count-leading-zeros);
// merging is element-wise addition, so per-thread histograms combine exactly.
//
// Why not store every sample? A 5-minute run at 50k req/s is 15 M samples; the histogram is constant
// size, mergeable across threads and seconds, and accurate enough for p99.9.

#include <cstdint>
#include <string>
#include <vector>

namespace graphion::loadgen {

class Histogram {
 public:
  explicit Histogram(unsigned precision_bits = 8);

  void record(std::uint64_t value);
  void merge(const Histogram& other);  // same precision required
  void reset();

  std::uint64_t count() const noexcept { return count_; }
  std::uint64_t min() const noexcept { return count_ ? min_ : 0; }
  std::uint64_t max() const noexcept { return max_; }
  double mean() const noexcept { return count_ ? static_cast<double>(sum_) / static_cast<double>(count_) : 0.0; }

  // Value at percentile p in [0, 100]: the highest value equivalent to the bucket containing the
  // ceil(p/100 * count)-th smallest sample (never under-reports). p = 100 returns the exact max.
  std::uint64_t percentile(double p) const;

  // Bucket math, public for tests.
  std::size_t index_of(std::uint64_t v) const;
  std::uint64_t lowest_in(std::size_t index) const;
  std::uint64_t highest_in(std::size_t index) const;

 private:
  unsigned sub_bits_;       // log2(sub-buckets per octave) + 1
  std::uint64_t sub_count_; // 2^sub_bits_: values below this are counted exactly
  std::vector<std::uint64_t> counts_;
  std::uint64_t count_ = 0, sum_ = 0, min_ = UINT64_MAX, max_ = 0;
};

}  // namespace graphion::loadgen
