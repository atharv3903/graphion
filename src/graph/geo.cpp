#include "graph/geo.h"

#include <cmath>
#include <numbers>

namespace graphion::geo {

double haversine_m(double lat1, double lon1, double lat2, double lon2) {
  constexpr double kDeg = std::numbers::pi / 180.0;
  const double p1 = lat1 * kDeg, p2 = lat2 * kDeg;
  const double dp = (lat2 - lat1) * kDeg, dl = (lon2 - lon1) * kDeg;
  const double a = std::sin(dp / 2) * std::sin(dp / 2) + std::cos(p1) * std::cos(p2) * std::sin(dl / 2) * std::sin(dl / 2);
  return 2.0 * kEarthRadiusM * std::atan2(std::sqrt(a), std::sqrt(1.0 - a));
}

namespace {
// Rotate/flip a quadrant so the sub-curve has the canonical orientation.
void rot(std::uint32_t n, std::uint32_t& x, std::uint32_t& y, std::uint32_t rx, std::uint32_t ry) {
  if (ry == 0) {
    if (rx == 1) {
      x = n - 1 - x;
      y = n - 1 - y;
    }
    std::swap(x, y);
  }
}
}  // namespace

std::uint64_t hilbert_xy2d(std::uint32_t n, std::uint32_t x, std::uint32_t y) {
  std::uint64_t d = 0;
  for (std::uint32_t s = n / 2; s > 0; s /= 2) {
    const std::uint32_t rx = (x & s) ? 1u : 0u;
    const std::uint32_t ry = (y & s) ? 1u : 0u;
    d += static_cast<std::uint64_t>(s) * s * ((3u * rx) ^ ry);
    rot(n, x, y, rx, ry);
  }
  return d;
}

std::pair<std::uint32_t, std::uint32_t> hilbert_d2xy(std::uint32_t n, std::uint64_t d) {
  std::uint32_t x = 0, y = 0;
  std::uint64_t t = d;
  for (std::uint32_t s = 1; s < n; s *= 2) {
    const std::uint32_t rx = 1u & static_cast<std::uint32_t>(t / 2);
    const std::uint32_t ry = 1u & static_cast<std::uint32_t>(t ^ rx);
    rot(s, x, y, rx, ry);
    x += s * rx;
    y += s * ry;
    t /= 4;
  }
  return {x, y};
}

}  // namespace graphion::geo
