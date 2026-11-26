// Loads the tiny fixture into the separate `graphion_test` database (created by deploy/initdb) and
// checks that verification passes, and that it catches a corrupted row.

#include <gtest/gtest.h>

#include <filesystem>

#include "ingest/build_graph.h"
#include "ingest/db_loader.h"
#include "ingest/export.h"
#include "test_env.h"

using namespace graphion;

TEST(LoadGraph, FixtureLoadsAndVerifies) {
  REQUIRE_DB();
  auto res = ingest::ingest_osm_file(std::string(GRAPHION_SOURCE_DIR) + "/tests/fixtures/tiny.osm");
  const auto dir = std::filesystem::temp_directory_path() / "graphion_load_test";
  std::filesystem::create_directories(dir);
  ingest::write_nodes_tsv(res.graph, (dir / "nodes.tsv").string());
  ingest::write_edges_tsv(res.graph, (dir / "edges.tsv").string());
  ingest::write_edges_v1_tsv(res.graph, res.edge_origin, (dir / "edges_v1.tsv").string());

  auto p = testenv::params();
  p.database = "graphion_test";
  p.local_infile = true;
  mysql::Connection c(p);
  auto rep = ingest::load_graph_into_db(c, std::string(GRAPHION_SOURCE_DIR) + "/sql/schema_v2.sql", dir.string(),
                                        res.graph, 100);
  EXPECT_EQ(rep.node_rows, res.graph.n);
  EXPECT_EQ(rep.edge_rows, res.graph.m);
  EXPECT_EQ(rep.edge_v1_rows, res.graph.m);
  EXPECT_EQ(rep.verified_nodes, res.graph.n);

  // graph_meta reflects the graph.
  auto r = c.query("SELECT v FROM graph_meta WHERE k = 'node_count'");
  ASSERT_TRUE(r.next());
  EXPECT_EQ(std::string(r.get(0).value()), std::to_string(res.graph.n));

  // Corrupt one edge of node 0 (always sampled first): verification must fail.
  c.execute("UPDATE edges SET length_m = length_m + 1 WHERE src_node = 0 AND edge_seq = 0");
  EXPECT_THROW(ingest::verify_db(c, res.graph, 100), std::runtime_error);
  std::filesystem::remove_all(dir);
}

TEST(LoadGraph, SchemaSplitter) {
  auto stmts = ingest::split_sql_file(std::string(GRAPHION_SOURCE_DIR) + "/sql/schema_v2.sql");
  ASSERT_EQ(stmts.size(), 10u);  // 5 DROP + 5 CREATE (stage 8 added graph_changelog)
  EXPECT_EQ(stmts[0].rfind("DROP TABLE", 0), 0u);
  for (const auto& s : stmts) EXPECT_NE(s.back(), ';');
}
