// ingest: OSM file -> graph.bin + TSVs for MySQL + stats.json
//
//   ingest --in ../data/iitb.osm --out graph_out
//
// Deterministic: the same input produces byte-identical outputs (checked by scripts/measure_stage2.sh).

#include <CLI/CLI.hpp>
#include <fmt/format.h>

#include <cstdio>
#include <filesystem>
#include <fstream>

#include "graph/csr_graph.h"
#include "ingest/build_graph.h"
#include "ingest/export.h"

int main(int argc, char** argv) {
  std::string in, out = "graph_out";
  bool no_contract = false, no_scc = false, osm_order = false;
  CLI::App app{"ingest: build the routable graph from an OSM extract"};
  app.add_option("--in", in, "OSM file (.osm, .osm.pbf, ...)")->required();
  app.add_option("--out", out, "Output directory");
  app.add_flag("--no-contract", no_contract, "Keep every OSM node as a graph node (for verification)");
  app.add_flag("--no-scc", no_scc, "Do not restrict to the largest strongly connected component");
  app.add_flag("--osm-order", osm_order, "Number nodes by OSM id instead of Hilbert order");
  CLI11_PARSE(app, argc, argv);

  try {
    graphion::ingest::IngestOptions opt;
    opt.contract = !no_contract;
    opt.largest_scc = !no_scc;
    opt.hilbert_order = !osm_order;
    auto res = graphion::ingest::ingest_osm_file(in, opt);

    std::filesystem::create_directories(out);
    graphion::save_graph(res.graph, out + "/graph.bin");
    graphion::ingest::write_nodes_tsv(res.graph, out + "/nodes.tsv");
    graphion::ingest::write_edges_tsv(res.graph, out + "/edges.tsv");
    graphion::ingest::write_edges_v1_tsv(res.graph, res.edge_origin, out + "/edges_v1.tsv");
    const std::string json = graphion::ingest::stats_to_json(res.stats);
    std::ofstream(out + "/stats.json") << json << "\n";
    std::printf("%s\n", json.c_str());
    std::fprintf(stderr, "graph: %u nodes, %u edges, checksum %016llx -> %s/\n", res.graph.n, res.graph.m,
                 static_cast<unsigned long long>(res.graph.checksum()), out.c_str());
  } catch (const std::exception& e) {
    std::fprintf(stderr, "ingest: %s\n", e.what());
    return 1;
  }
  return 0;
}
