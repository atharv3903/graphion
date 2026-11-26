#include "ingest/osm_rules.h"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <string>

using namespace graphion::ingest;

namespace {
TagGet tags(std::map<std::string, std::string> m) {
  auto shared = std::make_shared<std::map<std::string, std::string>>(std::move(m));
  return [shared](std::string_view k) -> const char* {
    auto it = shared->find(std::string(k));
    return it == shared->end() ? nullptr : it->second.c_str();
  };
}
}  // namespace

TEST(OsmRules, ParseMaxspeed) {
  EXPECT_EQ(parse_maxspeed("50"), 50u);
  EXPECT_EQ(parse_maxspeed(" 40 "), 40u);
  EXPECT_EQ(parse_maxspeed("30 mph"), 48u);  // 30 * 1.609 = 48.3
  EXPECT_EQ(parse_maxspeed("60 km/h"), 60u);
  EXPECT_EQ(parse_maxspeed("50;30"), 50u);   // multiple values: first one
  EXPECT_EQ(parse_maxspeed("IN:urban"), 50u);
  EXPECT_EQ(parse_maxspeed("none"), std::nullopt);
  EXPECT_EQ(parse_maxspeed("signals"), std::nullopt);
  EXPECT_EQ(parse_maxspeed("2"), std::nullopt);    // implausible
  EXPECT_EQ(parse_maxspeed("50 knots"), std::nullopt);
  EXPECT_EQ(parse_maxspeed(""), std::nullopt);
}

TEST(OsmRules, DrivableClasses) {
  EXPECT_TRUE(classify_way(tags({{"highway", "primary"}})));
  EXPECT_TRUE(classify_way(tags({{"highway", "residential"}})));
  EXPECT_TRUE(classify_way(tags({{"highway", "service"}})));
  EXPECT_FALSE(classify_way(tags({{"highway", "footway"}})));
  EXPECT_FALSE(classify_way(tags({{"highway", "cycleway"}})));
  EXPECT_FALSE(classify_way(tags({{"highway", "steps"}})));
  EXPECT_FALSE(classify_way(tags({{"building", "yes"}})));
  EXPECT_FALSE(classify_way(tags({{"highway", "pedestrian"}, {"area", "yes"}})));
}

TEST(OsmRules, Access) {
  EXPECT_FALSE(classify_way(tags({{"highway", "residential"}, {"access", "private"}})));
  EXPECT_FALSE(classify_way(tags({{"highway", "residential"}, {"motor_vehicle", "no"}})));
  // A more specific motor_vehicle=yes overrides access=no.
  EXPECT_TRUE(classify_way(tags({{"highway", "residential"}, {"access", "no"}, {"motor_vehicle", "yes"}})));
  EXPECT_FALSE(classify_way(tags({{"highway", "service"}, {"service", "parking_aisle"}})));
}

TEST(OsmRules, Direction) {
  EXPECT_EQ(classify_way(tags({{"highway", "primary"}}))->dir, Direction::Both);
  EXPECT_EQ(classify_way(tags({{"highway", "primary"}, {"oneway", "yes"}}))->dir, Direction::Forward);
  EXPECT_EQ(classify_way(tags({{"highway", "primary"}, {"oneway", "-1"}}))->dir, Direction::Backward);
  EXPECT_EQ(classify_way(tags({{"highway", "tertiary"}, {"junction", "roundabout"}}))->dir, Direction::Forward);
  EXPECT_EQ(classify_way(tags({{"highway", "motorway"}}))->dir, Direction::Forward);
  // Explicit oneway=no beats the implied oneway of a motorway.
  EXPECT_EQ(classify_way(tags({{"highway", "motorway"}, {"oneway", "no"}}))->dir, Direction::Both);
}

TEST(OsmRules, Speed) {
  auto r = classify_way(tags({{"highway", "secondary"}, {"maxspeed", "60"}}));
  EXPECT_EQ(r->speed_kmph, 60u);
  EXPECT_TRUE(r->speed_from_tag);
  r = classify_way(tags({{"highway", "secondary"}, {"maxspeed", "none"}}));
  EXPECT_EQ(r->speed_kmph, default_speed_kmph("secondary"));
  EXPECT_FALSE(r->speed_from_tag);
}
