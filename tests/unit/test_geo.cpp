#include "graph/geo.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdlib>
#include <set>

using namespace graphion::geo;

TEST(Geo, HaversineKnownDistances) {
  EXPECT_DOUBLE_EQ(haversine_m(19.13, 72.91, 19.13, 72.91), 0.0);
  // 0.001 degree of latitude = R * pi/180 * 0.001 ~ 111.195 m anywhere.
  EXPECT_NEAR(haversine_m(19.13, 72.91, 19.131, 72.91), 111.195, 0.01);
  // Longitude degrees shrink with cos(latitude): at 19.13 deg, 0.001 deg lon ~ 105.06 m.
  EXPECT_NEAR(haversine_m(19.13, 72.91, 19.13, 72.911), 111.195 * std::cos(19.13 * 3.141592653589793 / 180), 0.05);
  // Symmetric.
  EXPECT_DOUBLE_EQ(haversine_m(19.1, 72.8, 19.2, 72.9), haversine_m(19.2, 72.9, 19.1, 72.8));
}

TEST(Geo, HilbertIsABijectionAndInverse) {
  constexpr std::uint32_t n = 64;
  std::set<std::uint64_t> seen;
  for (std::uint32_t x = 0; x < n; ++x)
    for (std::uint32_t y = 0; y < n; ++y) {
      const auto d = hilbert_xy2d(n, x, y);
      EXPECT_LT(d, std::uint64_t{n} * n);
      seen.insert(d);
      const auto [rx, ry] = hilbert_d2xy(n, d);
      EXPECT_EQ(rx, x);
      EXPECT_EQ(ry, y);
    }
  EXPECT_EQ(seen.size(), std::size_t{n} * n);
}

TEST(Geo, HilbertConsecutiveCellsAreAdjacent) {
  // The defining property: stepping one position along the curve moves to a neighbouring cell.
  constexpr std::uint32_t n = 256;
  for (std::uint64_t d = 0; d + 1 < std::uint64_t{n} * n; ++d) {
    const auto [x1, y1] = hilbert_d2xy(n, d);
    const auto [x2, y2] = hilbert_d2xy(n, d + 1);
    const auto manhattan = std::abs(static_cast<int>(x1) - static_cast<int>(x2)) +
                           std::abs(static_cast<int>(y1) - static_cast<int>(y2));
    ASSERT_EQ(manhattan, 1) << "at d=" << d;
  }
}
