#include "ingest/osm_rules.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>

namespace graphion::ingest {

namespace {

bool eq(const char* a, std::string_view b) { return a != nullptr && std::string_view(a) == b; }

bool any_of(const char* v, std::initializer_list<std::string_view> options) {
  if (!v) return false;
  const std::string_view s(v);
  return std::any_of(options.begin(), options.end(), [&](std::string_view o) { return s == o; });
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

}  // namespace

bool is_drivable_class(std::string_view h) {
  static constexpr std::array<std::string_view, 15> kClasses{
      "motorway",       "motorway_link", "trunk",        "trunk_link",   "primary",
      "primary_link",   "secondary",     "secondary_link", "tertiary",   "tertiary_link",
      "unclassified",   "residential",   "living_street", "service",     "road"};
  return std::find(kClasses.begin(), kClasses.end(), h) != kClasses.end();
}

std::uint32_t default_speed_kmph(std::string_view h) {
  if (h == "motorway") return 80;
  if (h == "trunk") return 60;
  if (h == "primary") return 50;
  if (h == "secondary") return 40;
  if (h == "tertiary") return 35;
  if (h == "motorway_link") return 50;
  if (h == "trunk_link") return 40;
  if (h == "primary_link" || h == "secondary_link" || h == "tertiary_link") return 30;
  if (h == "unclassified" || h == "road") return 30;
  if (h == "residential") return 25;
  if (h == "living_street" || h == "service") return 15;
  return 20;
}

std::optional<std::uint32_t> parse_maxspeed(std::string_view value) {
  value = trim(value);
  if (const auto semi = value.find(';'); semi != std::string_view::npos) value = trim(value.substr(0, semi));
  if (value.empty()) return std::nullopt;

  // Country-implicit limits (zone values). India's are not uniform by law; use common urban/rural values.
  if (value == "IN:urban") return 50;
  if (value == "IN:rural") return 70;
  if (value == "IN:motorway") return 100;
  if (value == "walk") return 5;

  std::size_t i = 0;
  double num = 0;
  bool any_digit = false;
  while (i < value.size() && (std::isdigit(static_cast<unsigned char>(value[i])) || value[i] == '.')) {
    if (value[i] != '.') any_digit = true;
    ++i;
  }
  if (!any_digit) return std::nullopt;
  try {
    num = std::stod(std::string(value.substr(0, i)));
  } catch (...) {
    return std::nullopt;
  }
  const std::string_view unit = trim(value.substr(i));
  if (unit == "mph") num *= 1.609344;
  else if (!unit.empty() && unit != "km/h" && unit != "kmh" && unit != "kph") return std::nullopt;
  const auto kmh = static_cast<long>(std::lround(num));
  if (kmh < 5 || kmh > 150) return std::nullopt;  // implausible for this network
  return static_cast<std::uint32_t>(kmh);
}

std::optional<WayRule> classify_way(const TagGet& tag) {
  const char* hw = tag("highway");
  if (!hw || !is_drivable_class(hw)) return std::nullopt;
  if (eq(tag("area"), "yes")) return std::nullopt;  // squares/plazas drawn as closed highway areas

  // Access: general access first, then the more specific motor_vehicle / motorcar override it.
  const char* access = tag("access");
  bool allowed = !any_of(access, {"no", "private"});
  for (const char* key : {"motor_vehicle", "motorcar"}) {
    const char* v = tag(key);
    if (any_of(v, {"no", "private"})) allowed = false;
    if (any_of(v, {"yes", "designated", "permissive", "destination"})) allowed = true;
  }
  if (!allowed) return std::nullopt;

  // Service roads: keep plain service roads and alleys (campus/colony roads), drop parking aisles
  // and similar micro-geometry that adds nodes without useful routes.
  if (std::string_view(hw) == "service" &&
      any_of(tag("service"), {"parking_aisle", "drive-through", "emergency_access"})) {
    return std::nullopt;
  }

  WayRule r;
  r.highway = hw;

  // Direction. Explicit oneway tag wins; otherwise roundabouts and motorways are implicitly oneway.
  const char* ow = tag("oneway");
  if (any_of(ow, {"yes", "true", "1"})) {
    r.dir = Direction::Forward;
  } else if (any_of(ow, {"-1", "reverse"})) {
    r.dir = Direction::Backward;
  } else if (any_of(ow, {"no", "false", "0"})) {
    r.dir = Direction::Both;
  } else if (any_of(tag("junction"), {"roundabout", "circular"}) ||
             r.highway == "motorway" || r.highway == "motorway_link") {
    r.dir = Direction::Forward;
  }

  if (const char* ms = tag("maxspeed")) {
    if (auto v = parse_maxspeed(ms)) {
      r.speed_kmph = *v;
      r.speed_from_tag = true;
    }
  }
  if (r.speed_kmph == 0) r.speed_kmph = default_speed_kmph(r.highway);
  return r;
}

}  // namespace graphion::ingest
