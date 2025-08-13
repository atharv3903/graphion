// load_graph: create schema v2, bulk-load graph_out/*.tsv into MySQL, write graph_meta, verify.
//
//   source scripts/env.sh && load_graph --dir graph_out --schema sql/schema_v2.sql
//   load_graph --dir graph_out --verify-only        (re-check an existing load)

#include <CLI/CLI.hpp>

#include <cstdio>
#include <filesystem>

#include "config/config.h"
#include "graph/csr_graph.h"
#include "ingest/db_loader.h"
#include "store/mysql.h"

int main(int argc, char** argv) {
  std::string dir = "graph_out", schema = "sql/schema_v2.sql", database;
  std::uint32_t samples = 2000;
  bool verify_only = false;
  CLI::App app{"load_graph: load the ingested graph into MySQL"};
  app.add_option("--dir", dir, "Directory with graph.bin and TSVs");
  app.add_option("--schema", schema, "Schema SQL file");
  app.add_option("--verify-samples", samples, "Random nodes whose adjacency is compared");
  app.add_option("--database", database, "Override database name (tests use graphion_test)");
  app.add_flag("--verify-only", verify_only, "Only verify an existing load");
  CLI11_PARSE(app, argc, argv);

  graphion::ServerConfig cfg;
  cfg.db.user = "graphion";
  cfg.db.database = "graphion";
  cfg.db.port = 3307;
  graphion::apply_env(cfg);
  if (!database.empty()) cfg.db.database = database;
  cfg.db.local_infile = true;
  cfg.db.read_timeout_s = 600;  // bulk loads and ANALYZE can take longer than a normal query

  try {
    graphion::mysql::library_init();
    const auto g = graphion::load_graph(dir + "/graph.bin");
    graphion::mysql::Connection conn(cfg.db);
    if (verify_only) {
      const auto k = graphion::ingest::verify_db(conn, g, samples);
      std::printf("{\"verified_nodes\":%u,\"ok\":true}\n", k);
    } else {
      const auto abs_dir = std::filesystem::absolute(dir).lexically_normal().string();
      const auto rep = graphion::ingest::load_graph_into_db(conn, schema, abs_dir, g, samples);
      std::printf("%s\n", graphion::ingest::to_json(rep).c_str());
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "load_graph: %s\n", e.what());
    return 1;
  }
  graphion::mysql::library_end();
  return 0;
}
