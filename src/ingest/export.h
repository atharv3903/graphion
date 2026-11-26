#pragma once
// Tab-separated exports for MySQL's LOAD DATA, plus the v1-layout table used for comparison.
//
//   nodes.tsv     node_id, osm_id, lat_e7, lon_e7                         (sorted by node_id)
//   edges.tsv     src_node, edge_seq, dst_node, edge_id, length_m,
//                 base_speed_kmph, cur_speed_kmph, closed                  (sorted by (src, seq) = PK order)
//   edges_v1.tsv  src_node(osm id), dst_node(osm id), distance_m, speed_kmph, closed
//                 in the order the edges appeared in OSM ways, like the Go v1 importer inserted them

#include <string>
#include <vector>

#include "graph/csr_graph.h"

namespace graphion::ingest {

void write_nodes_tsv(const CsrGraph& g, const std::string& path);
void write_edges_tsv(const CsrGraph& g, const std::string& path);
void write_edges_v1_tsv(const CsrGraph& g, const std::vector<std::uint64_t>& edge_origin, const std::string& path);

}  // namespace graphion::ingest
