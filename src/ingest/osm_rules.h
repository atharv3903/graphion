#pragma once
// Which OSM ways are drivable roads, in which direction, at what speed.
// Pure functions over a tag lookup, so they are unit-tested without any OSM file.
//
// Sources for the rules: OSM wiki pages Key:highway, Key:oneway, Key:junction, Key:maxspeed,
// Key:access. Default speeds are deliberately modest urban values for Mumbai traffic
// (documented in docs/STAGE_2_REPORT.md); they only need to be plausible and consistent.

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace graphion::ingest {

// Returns the tag value or nullptr if absent.
using TagGet = std::function<const char*(std::string_view key)>;

enum class Direction { Both, Forward, Backward };

struct WayRule {
  std::string highway;     // highway class, e.g. "primary"
  Direction dir = Direction::Both;
  std::uint32_t speed_kmph = 0;
  bool speed_from_tag = false;  // true if maxspeed was present and parsed
};

// nullopt if the way is not part of the drivable network.
std::optional<WayRule> classify_way(const TagGet& tag);

// Parses an OSM maxspeed value into km/h: "50", "30 mph", "IN:urban", "50;40" (first wins).
// nullopt for values that do not give a usable limit ("none", "signals", "variable", garbage).
std::optional<std::uint32_t> parse_maxspeed(std::string_view value);

// Default speed for a highway class when no maxspeed is tagged.
std::uint32_t default_speed_kmph(std::string_view highway);

// True for highway values included in the car network.
bool is_drivable_class(std::string_view highway);

}  // namespace graphion::ingest
