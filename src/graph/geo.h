#pragma once
// Geometry helpers: great-circle distance and the Hilbert space-filling curve.

#include <cstdint>
#include <utility>

namespace graphion::geo {

constexpr double kEarthRadiusM = 6371008.8;  // mean Earth radius (IUGG)

// Great-circle distance in metres between two points given in degrees (haversine formula).
// Accurate to ~0.5% vs the ellipsoid, far below OSM's own positional error for road nodes.
double haversine_m(double lat1, double lon1, double lat2, double lon2);

// Coordinates are stored as fixed-point int32 in units of 1e-7 degree (the same as OSM/libosmium):
// ±180° fits in int32, resolution ~1.1 cm, and integers compare and hash exactly.
inline double e7_to_deg(std::int32_t v) { return static_cast<double>(v) * 1e-7; }

// Hilbert curve on an n x n grid (n a power of two): maps cell (x, y) to its position d along the
// curve. Consecutive d values are always adjacent cells, and nearby cells tend to have nearby d,
// with fewer long jumps than row-major or Z-order. Classic iterative algorithm (rotate/flip per level).
std::uint64_t hilbert_xy2d(std::uint32_t n, std::uint32_t x, std::uint32_t y);
// Inverse, used by tests.
std::pair<std::uint32_t, std::uint32_t> hilbert_d2xy(std::uint32_t n, std::uint64_t d);

}  // namespace graphion::geo
