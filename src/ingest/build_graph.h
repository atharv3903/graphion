#pragma once
// OSM file -> routable CsrGraph.
//
// Pipeline (each step's counts are recorded in IngestStats):
//   1. Read      libosmium reads nodes and ways; node locations are attached to way node lists.
//   2. Filter    keep drivable ways (osm_rules.h); record direction and speed per way.
//   3. Contract  a graph node is an OSM node that is a way endpoint or shared by >= 2 ways;
//                consecutive pieces between graph nodes become one edge whose length is the sum
//                of the haversine lengths of its segments (degree-2 contraction).
//   4. Clean     drop self loops; keep only the cheapest of parallel edges u->v.
//   5. SCC       keep the largest strongly connected component, so every node can reach every other.
//   6. Order     renumber nodes along a Hilbert curve over their coordinates, so nodes close in
//                space get close ids (and 128 consecutive ids form a compact neighbourhood).
//   7. CSR       edges sorted by (src, dst, cost); edge index = stable edge id.

#include <cstdint>
#include <string>
#include <vector>

#include "graph/csr_graph.h"

namespace graphion::ingest {

struct IngestOptions {
  bool contract = true;       // false: every OSM node on a kept way becomes a graph node
  bool largest_scc = true;
  bool hilbert_order = true;  // false: order by OSM node id
  std::uint32_t block_shift = 7;
  std::uint64_t random_seed = 42;  // for the random-order locality baseline only
};

struct Locality {
  double same_block_frac = 0;     // fraction of edges whose endpoints share a 128-node block
  double mean_abs_id_gap = 0;     // mean |id(u) - id(v)| over edges
  std::uint64_t blocks_touched_per_1k_edges = 0;  // distinct (block(u), block(v)) pairs per 1000 edges
};

struct IngestStats {
  // read
  std::uint64_t osm_nodes = 0, osm_ways = 0;
  // filter
  std::uint64_t ways_kept = 0, ways_rejected = 0, ways_missing_location = 0, ways_oneway = 0,
                ways_with_maxspeed = 0, way_node_refs = 0, distinct_way_nodes = 0;
  // contract / clean
  std::uint64_t graph_nodes = 0, edges_raw = 0, self_loops_dropped = 0, parallel_dropped = 0;
  // scc
  std::uint64_t scc_count = 0, scc_largest = 0, nodes_dropped_scc = 0, edges_dropped_scc = 0;
  // final
  std::uint64_t nodes = 0, edges = 0;
  double total_length_km = 0;  // sum over directed edges
  double avg_out_degree = 0;
  // ordering quality (same final edge set under different node orderings)
  Locality hilbert, osm_id_order, random_order;
  // timings (seconds)
  double t_read = 0, t_build = 0, t_scc = 0, t_order = 0, t_total = 0;
};

struct IngestResult {
  CsrGraph graph;
  IngestStats stats;
  // For each final edge: key giving the order in which the edge appeared in the OSM ways
  // (way index << 24 | position). Used to export a "v1-style" table in insertion order.
  std::vector<std::uint64_t> edge_origin;
};

IngestResult ingest_osm_file(const std::string& path, const IngestOptions& opt = {});

std::string stats_to_json(const IngestStats& s);

}  // namespace graphion::ingest
