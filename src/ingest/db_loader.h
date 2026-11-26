#pragma once
// Loads an ingested graph into MySQL and verifies the database against the in-memory graph.

#include <cstdint>
#include <string>
#include <vector>

#include "graph/csr_graph.h"
#include "store/mysql.h"

namespace graphion::ingest {

struct LoadReport {
  double t_schema = 0, t_nodes = 0, t_edges = 0, t_edges_v1 = 0, t_meta = 0, t_analyze = 0, t_verify = 0;
  std::uint64_t node_rows = 0, edge_rows = 0, edge_v1_rows = 0;
  std::uint32_t verified_nodes = 0;
};

// Runs every statement in `schema_sql_path`, then LOAD DATA LOCAL INFILE for nodes.tsv, edges.tsv,
// edges_v1.tsv found in `dir`, writes graph_meta, ANALYZEs the tables and verifies.
// The connection must have been opened with ConnParams::local_infile = true.
LoadReport load_graph_into_db(mysql::Connection& conn, const std::string& schema_sql_path, const std::string& dir,
                              const CsrGraph& g, std::uint32_t verify_samples, std::uint64_t seed = 7);

// Row counts and, for `samples` random nodes, coordinates and full adjacency must match `g`.
// Throws std::runtime_error on the first mismatch. Returns the number of nodes checked.
std::uint32_t verify_db(mysql::Connection& conn, const CsrGraph& g, std::uint32_t samples, std::uint64_t seed = 7);

// Splits a .sql file into statements (';' at end of a non-comment line).
std::vector<std::string> split_sql_file(const std::string& path);

std::string to_json(const LoadReport& r);

}  // namespace graphion::ingest
