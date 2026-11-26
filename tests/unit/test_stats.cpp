#include "util/stats.h"

#include <gtest/gtest.h>

using graphion::percentile_sorted;
using graphion::summarize;

TEST(Stats, NearestRankPercentiles) {
  std::vector<double> v;
  for (int i = 1; i <= 100; ++i) v.push_back(i);  // 1..100
  EXPECT_DOUBLE_EQ(percentile_sorted(v, 50), 50);
  EXPECT_DOUBLE_EQ(percentile_sorted(v, 90), 90);
  EXPECT_DOUBLE_EQ(percentile_sorted(v, 99), 99);
  EXPECT_DOUBLE_EQ(percentile_sorted(v, 100), 100);
  EXPECT_DOUBLE_EQ(percentile_sorted(v, 0), 1);
}

TEST(Stats, SmallSamples) {
  std::vector<double> v{10, 20, 30};
  EXPECT_DOUBLE_EQ(percentile_sorted(v, 50), 20);   // ceil(1.5) = 2nd
  EXPECT_DOUBLE_EQ(percentile_sorted(v, 99), 30);   // ceil(2.97) = 3rd
  EXPECT_DOUBLE_EQ(percentile_sorted({}, 50), 0);
}

TEST(Stats, SummarizeSortsAndAverages) {
  auto s = summarize({5, 1, 4, 2, 3});
  EXPECT_EQ(s.count, 5u);
  EXPECT_DOUBLE_EQ(s.min, 1);
  EXPECT_DOUBLE_EQ(s.max, 5);
  EXPECT_DOUBLE_EQ(s.mean, 3);
  EXPECT_DOUBLE_EQ(s.p50, 3);
}
