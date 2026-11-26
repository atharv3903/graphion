#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "store/mysql.h"
#include "test_env.h"

using namespace graphion;
using mysql::Value;

TEST(MySQL, ConnectAndPing) {
  REQUIRE_DB();
  mysql::Connection c(testenv::params());
  EXPECT_NO_THROW(c.ping());
  EXPECT_FALSE(c.broken());
}

TEST(MySQL, BadCredentialsThrowWithCode) {
  REQUIRE_DB();
  auto p = testenv::params();
  p.password = "definitely-wrong";
  try {
    mysql::Connection c(p);
    FAIL() << "expected an exception";
  } catch (const mysql::Error& e) {
    EXPECT_EQ(e.code(), 1045u);  // ER_ACCESS_DENIED_ERROR
  }
}

TEST(MySQL, TextQueryAndNulls) {
  REQUIRE_DB();
  mysql::Connection c(testenv::params());
  auto r = c.query("SELECT 1, 'abc', NULL");
  ASSERT_EQ(r.columns(), 3u);
  ASSERT_TRUE(r.next());
  EXPECT_EQ(r.get(0).value(), "1");
  EXPECT_EQ(r.get(1).value(), "abc");
  EXPECT_FALSE(r.get(2).has_value());  // NULL is distinguishable from ""
  EXPECT_FALSE(r.next());
}

TEST(MySQL, SyntaxErrorThrowsButConnectionSurvives) {
  REQUIRE_DB();
  mysql::Connection c(testenv::params());
  try {
    c.query("SELEC nonsense");
    FAIL();
  } catch (const mysql::Error& e) {
    EXPECT_EQ(e.code(), 1064u);  // ER_PARSE_ERROR
    EXPECT_FALSE(e.connection_lost());
  }
  EXPECT_FALSE(c.broken());
  EXPECT_NO_THROW(c.ping());
}

TEST(MySQL, PreparedStatementTypedRoundTrip) {
  REQUIRE_DB();
  mysql::Connection c(testenv::params());
  auto st = c.prepare("SELECT ?, ?, ?, ?, ?");
  ASSERT_EQ(st->param_count(), 5u);
  std::vector<Value> params{Value{std::int64_t{-42}}, Value{std::uint64_t{18446744073709551615ULL}},
                            Value{3.25}, Value{std::string("héllo")}, Value{}};
  st->execute(params);
  std::vector<Value> row;
  ASSERT_TRUE(st->fetch(row));
  ASSERT_EQ(row.size(), 5u);
  // Parameters echoed by SELECT ? come back typed by the server's inference; check values loosely.
  auto as_text = [](const Value& v) -> std::string {
    if (auto* s = std::get_if<std::string>(&v)) return *s;
    if (auto* i = std::get_if<std::int64_t>(&v)) return std::to_string(*i);
    if (auto* u = std::get_if<std::uint64_t>(&v)) return std::to_string(*u);
    if (auto* d = std::get_if<double>(&v)) return std::to_string(*d);
    return "NULL";
  };
  EXPECT_EQ(as_text(row[0]), "-42");
  EXPECT_EQ(as_text(row[1]), "18446744073709551615");
  EXPECT_NEAR(std::stod(as_text(row[2])), 3.25, 1e-9);
  EXPECT_EQ(as_text(row[3]), "héllo");
  EXPECT_TRUE(std::holds_alternative<std::monostate>(row[4]));
  EXPECT_FALSE(st->fetch(row));
}

TEST(MySQL, PreparedStatementLongStringGrowsBuffer) {
  REQUIRE_DB();
  mysql::Connection c(testenv::params());
  auto st = c.prepare("SELECT REPEAT('x', ?)");
  for (std::int64_t n : {10, 5000, 70000, 3}) {  // grow past the 256-byte initial buffer, then shrink
    std::vector<Value> p{Value{n}};
    st->execute(p);
    std::vector<Value> row;
    ASSERT_TRUE(st->fetch(row));
    ASSERT_TRUE(std::holds_alternative<std::string>(row[0]));
    EXPECT_EQ(std::get<std::string>(row[0]).size(), static_cast<std::size_t>(n));
    EXPECT_EQ(std::get<std::string>(row[0]), std::string(static_cast<std::size_t>(n), 'x'));
  }
}

TEST(MySQL, DmlAffectedRowsAndTypedColumns) {
  REQUIRE_DB();
  mysql::Connection c(testenv::params());
  c.execute("DROP TEMPORARY TABLE IF EXISTS t_stage1");
  c.execute("CREATE TEMPORARY TABLE t_stage1 (id INT UNSIGNED PRIMARY KEY, v BIGINT, d DOUBLE, s VARCHAR(20))");
  auto ins = c.prepare("INSERT INTO t_stage1 VALUES (?, ?, ?, ?)");
  for (std::uint64_t i = 1; i <= 3; ++i) {
    std::vector<Value> p{Value{i}, Value{static_cast<std::int64_t>(i) * -10}, Value{static_cast<double>(i) / 2},
                         Value{"row" + std::to_string(i)}};
    ins->execute(p);
    EXPECT_EQ(ins->affected_rows(), 1u);
  }
  EXPECT_EQ(c.execute("UPDATE t_stage1 SET v = v - 1 WHERE id >= 2"), 2u);

  auto sel = c.prepare("SELECT id, v, d, s FROM t_stage1 WHERE id >= ? ORDER BY id");
  std::vector<Value> p{Value{std::uint64_t{2}}};
  sel->execute(p);
  std::vector<Value> row;
  ASSERT_TRUE(sel->fetch(row));
  EXPECT_EQ(std::get<std::uint64_t>(row[0]), 2u);  // INT UNSIGNED -> uint64
  EXPECT_EQ(std::get<std::int64_t>(row[1]), -21);  // BIGINT -> int64
  EXPECT_DOUBLE_EQ(std::get<double>(row[2]), 1.0);
  EXPECT_EQ(std::get<std::string>(row[3]), "row2");
  ASSERT_TRUE(sel->fetch(row));
  EXPECT_EQ(std::get<std::uint64_t>(row[0]), 3u);
  EXPECT_FALSE(sel->fetch(row));
}

TEST(MySQL, WrongParamCountIsRejected) {
  REQUIRE_DB();
  mysql::Connection c(testenv::params());
  auto st = c.prepare("SELECT ?");
  EXPECT_THROW(st->execute({}), mysql::Error);
}

// Kill our own server-side session from another connection: the next call must report
// "connection lost" and mark the Connection broken, so the pool will not reuse it.
TEST(MySQL, KilledConnectionIsDetectedAsBroken) {
  REQUIRE_DB();
  mysql::Connection victim(testenv::params());
  mysql::Connection killer(testenv::params());
  killer.execute("KILL CONNECTION " + std::to_string(victim.server_thread_id()));
  try {
    victim.ping();
    FAIL() << "ping on a killed connection should fail";
  } catch (const mysql::Error& e) {
    EXPECT_TRUE(e.connection_lost()) << e.what();
  }
  EXPECT_TRUE(victim.broken());
}
