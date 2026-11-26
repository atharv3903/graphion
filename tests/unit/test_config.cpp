#include "config/config.h"

#include <gtest/gtest.h>

using graphion::parse_config;
using graphion::ParseExit;
using graphion::ServerConfig;

TEST(Config, DefaultsAndOverrides) {
  auto r = parse_config({"graphion-server", "--port", "9000", "--workers", "3", "--db-pool-size", "5"});
  ASSERT_TRUE(std::holds_alternative<ServerConfig>(r));
  const auto& c = std::get<ServerConfig>(r);
  EXPECT_EQ(c.port, 9000u);
  EXPECT_EQ(c.workers, 3u);
  EXPECT_EQ(c.db_pool_size, 5u);
  EXPECT_LE(c.db_prewarm, c.db_pool_size);  // prewarm is clamped to the pool size
}

TEST(Config, RejectsInvalidValues) {
  auto r = parse_config({"graphion-server", "--port", "70000"});
  ASSERT_TRUE(std::holds_alternative<ParseExit>(r));
  EXPECT_NE(std::get<ParseExit>(r).code, 0);
}

TEST(Config, HelpExitsWithZero) {
  auto r = parse_config({"graphion-server", "--help"});
  ASSERT_TRUE(std::holds_alternative<ParseExit>(r));
  EXPECT_EQ(std::get<ParseExit>(r).code, 0);
}

TEST(Config, DescribeNeverPrintsPassword) {
  ServerConfig c;
  c.db.password = "s3cret-value";
  EXPECT_EQ(graphion::describe(c).find("s3cret-value"), std::string::npos);
}
