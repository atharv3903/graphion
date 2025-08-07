#include "ingest/build_graph.h"

#include <fmt/format.h>
#include <osmium/handler.hpp>
#include <osmium/handler/node_locations_for_ways.hpp>
#include <osmium/index/map/sparse_mem_array.hpp>
#include <osmium/io/any_input.hpp>
#include <osmium/osm/way.hpp>
#include <osmium/visitor.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numeric>
#include <random>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include "graph/geo.h"
#include "ingest/osm_rules.h"
#include "ingest/scc.h"

namespace graphion::ingest {

namespace {

using Clock = std::chrono::steady_clock;
double secs(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }

struct WayNode {
  std::int64_t osm_id;
  std::int32_t lat_e7, lon_e7;
};

struct KeptWay {
  WayRule rule;
  std::vector<WayNode> nodes;
};

// libosmium handler: called for every node and way in file order.
class Collector : public osmium::handler::Handler {
 public:
  explicit Collector(IngestStats& s) : s_(s) {}

  void node(const osmium::Node&) { ++s_.osm_nodes; }

  void way(const osmium::Way& w) {
    ++s_.osm_ways;
    const osmium::TagList& tags = w.tags();
    TagGet get = [&tags](std::string_view key) -> const char* {
      return tags.get_value_by_key(std::string(key).c_str());
    };
    auto rule = classify_way(get);
    if (!rule || w.nodes().size() < 2) {
      ++s_.ways_rejected;
      return;
    }
    KeptWay kw;
    kw.rule = std::move(*rule);
    kw.nodes.reserve(w.nodes().size());
    for (const osmium::NodeRef& nr : w.nodes()) {
      if (!nr.location().valid()) {  // node missing from the extract
        ++s_.ways_missing_location;
        return;
      }
      kw.nodes.push_back({nr.ref(), nr.location().y(), nr.location().x()});
    }
    ++s_.ways_kept;
    if (kw.rule.dir != Direction::Both) ++s_.ways_oneway;
    if (kw.rule.speed_from_tag) ++s_.ways_with_maxspeed;
    s_.way_node_refs += kw.nodes.size();
    ways.push_back(std::move(kw));
  }

  std::vector<KeptWay> ways;

 private:
  IngestStats& s_;
};

struct TmpEdge {
  std::uint32_t u, v;
  std::uint32_t length_m;
  std::uint32_t speed;
  std::uint64_t origin;
  std::uint32_t cost() const { return travel_time_ms(length_m, speed); }
};

Locality measure_locality(const std::vector<std::uint32_t>& rank, const std::vector<TmpEdge>& edges,
                          std::uint32_t block_shift) {
  Locality l;
  if (edges.empty()) return l;
  std::uint64_t same = 0;
  double gap = 0;
  std::set<std::pair<std::uint32_t, std::uint32_t>> block_pairs;
  for (const auto& e : edges) {
    const std::uint32_t a = rank[e.u], b = rank[e.v];
    if ((a >> block_shift) == (b >> block_shift)) ++same;
    gap += std::abs(static_cast<double>(a) - static_cast<double>(b));
    block_pairs.emplace(a >> block_shift, b >> block_shift);
  }
  l.same_block_frac = static_cast<double>(same) / static_cast<double>(edges.size());
  l.mean_abs_id_gap = gap / static_cast<double>(edges.size());
  l.blocks_touched_per_1k_edges = block_pairs.size() * 1000 / edges.size();
  return l;
}

}  // namespace

IngestResult ingest_osm_file(const std::string& path, const IngestOptions& opt) {
  IngestResult res;
  IngestStats& st = res.stats;
  const auto t0 = Clock::now();

  // ---- 1-2. read + filter --------------------------------------------------------------------
  Collector collector(st);
  {
    using Index = osmium::index::map::SparseMemArray<osmium::unsigned_object_id_type, osmium::Location>;
    Index index;
    osmium::handler::NodeLocationsForWays<Index> locations(index);
    locations.ignore_errors();  // a way referencing a node outside the file gets an invalid location
    osmium::io::Reader reader(path, osmium::osm_entity_bits::node | osmium::osm_entity_bits::way);
    osmium::apply(reader, locations, collector);
    reader.close();
  }
  const auto t1 = Clock::now();
  st.t_read = secs(t0, t1);
  if (collector.ways.empty()) throw std::runtime_error("no drivable ways in " + path);

  // ---- 3. decide graph nodes -----------------------------------------------------------------
  std::unordered_map<std::int64_t, std::uint32_t> uses;  // occurrences across kept ways
  std::unordered_set<std::int64_t> endpoints;
  for (const auto& w : collector.ways) {
    for (const auto& n : w.nodes) ++uses[n.osm_id];
    endpoints.insert(w.nodes.front().osm_id);
    endpoints.insert(w.nodes.back().osm_id);
  }
  st.distinct_way_nodes = uses.size();
  auto is_graph_node = [&](std::int64_t id) {
    return !opt.contract || endpoints.count(id) > 0 || uses[id] >= 2;
  };

  // Temporary ids in first-seen order (deterministic: file order).
  std::unordered_map<std::int64_t, std::uint32_t> tmp_id;
  std::vector<WayNode> tmp_nodes;
  auto get_tmp = [&](const WayNode& wn) {
    auto [it, inserted] = tmp_id.emplace(wn.osm_id, static_cast<std::uint32_t>(tmp_nodes.size()));
    if (inserted) tmp_nodes.push_back(wn);
    return it->second;
  };

  // ---- contract ways into edges -------------------------------------------------------------
  std::vector<TmpEdge> edges;
  for (std::size_t wi = 0; wi < collector.ways.size(); ++wi) {
    const auto& w = collector.ways[wi];
    std::uint32_t seg_start = get_tmp(w.nodes[0]);
    double acc = 0;
    std::uint32_t pos = 0;
    for (std::size_t i = 1; i < w.nodes.size(); ++i) {
      const auto& a = w.nodes[i - 1];
      const auto& b = w.nodes[i];
      acc += geo::haversine_m(geo::e7_to_deg(a.lat_e7), geo::e7_to_deg(a.lon_e7), geo::e7_to_deg(b.lat_e7),
                              geo::e7_to_deg(b.lon_e7));
      if (!is_graph_node(b.osm_id)) continue;
      const std::uint32_t end = get_tmp(b);
      const auto len = static_cast<std::uint32_t>(std::max(1.0, std::round(acc)));
      const std::uint64_t origin = (static_cast<std::uint64_t>(wi) << 24) | pos++;
      if (w.rule.dir != Direction::Backward) edges.push_back({seg_start, end, len, w.rule.speed_kmph, origin});
      if (w.rule.dir != Direction::Forward) edges.push_back({end, seg_start, len, w.rule.speed_kmph, origin});
      seg_start = end;
      acc = 0;
    }
  }
  st.graph_nodes = tmp_nodes.size();
  st.edges_raw = edges.size();

  // ---- 4. clean: self loops, parallel edges (keep cheapest) --------------------------------
  const auto before_loops = edges.size();
  edges.erase(std::remove_if(edges.begin(), edges.end(), [](const TmpEdge& e) { return e.u == e.v; }), edges.end());
  st.self_loops_dropped = before_loops - edges.size();
  std::sort(edges.begin(), edges.end(), [](const TmpEdge& a, const TmpEdge& b) {
    if (a.u != b.u) return a.u < b.u;
    if (a.v != b.v) return a.v < b.v;
    if (a.cost() != b.cost()) return a.cost() < b.cost();
    return a.origin < b.origin;
  });
  const auto before_par = edges.size();
  edges.erase(std::unique(edges.begin(), edges.end(),
                          [](const TmpEdge& a, const TmpEdge& b) { return a.u == b.u && a.v == b.v; }),
              edges.end());
  st.parallel_dropped = before_par - edges.size();
  const auto t2 = Clock::now();
  st.t_build = secs(t1, t2);

  // ---- 5. largest SCC -------------------------------------------------------------------------
  const auto ntmp = static_cast<std::uint32_t>(tmp_nodes.size());
  std::vector<bool> keep(ntmp, true);
  {
    std::vector<std::uint32_t> first(ntmp + 1, 0), dst(edges.size());
    for (const auto& e : edges) ++first[e.u + 1];
    std::partial_sum(first.begin(), first.end(), first.begin());
    for (std::size_t i = 0; i < edges.size(); ++i) dst[i] = edges[i].v;  // edges already sorted by u
    const SccResult scc = tarjan_scc(ntmp, first, dst);
    st.scc_count = scc.count;
    st.scc_largest = scc.count ? scc.sizes[scc.largest] : 0;
    if (opt.largest_scc) {
      for (std::uint32_t v = 0; v < ntmp; ++v) keep[v] = scc.component[v] == scc.largest;
    }
  }
  const auto before_scc_edges = edges.size();
  edges.erase(std::remove_if(edges.begin(), edges.end(), [&](const TmpEdge& e) { return !keep[e.u] || !keep[e.v]; }),
              edges.end());
  st.edges_dropped_scc = before_scc_edges - edges.size();
  st.nodes_dropped_scc = static_cast<std::uint64_t>(std::count(keep.begin(), keep.end(), false));
  const auto t3 = Clock::now();
  st.t_scc = secs(t2, t3);

  // ---- 6. ordering ------------------------------------------------------------------------------
  std::vector<std::uint32_t> kept;
  for (std::uint32_t v = 0; v < ntmp; ++v)
    if (keep[v]) kept.push_back(v);
  const auto n = static_cast<std::uint32_t>(kept.size());

  std::int32_t min_lat = INT32_MAX, min_lon = INT32_MAX, max_lat = INT32_MIN, max_lon = INT32_MIN;
  for (std::uint32_t v : kept) {
    min_lat = std::min(min_lat, tmp_nodes[v].lat_e7);
    max_lat = std::max(max_lat, tmp_nodes[v].lat_e7);
    min_lon = std::min(min_lon, tmp_nodes[v].lon_e7);
    max_lon = std::max(max_lon, tmp_nodes[v].lon_e7);
  }
  // Quantise into a 65536 x 65536 grid over the bounding box (~0.2 m cells here) and take the
  // Hilbert index; ties (same cell) broken by OSM id for determinism.
  constexpr std::uint32_t kGrid = 1u << 16;
  auto quant = [](std::int32_t v, std::int32_t lo, std::int32_t hi) {
    if (hi <= lo) return 0u;
    const double f = static_cast<double>(v - lo) / static_cast<double>(hi - lo);
    return std::min<std::uint32_t>(kGrid - 1, static_cast<std::uint32_t>(f * (kGrid - 1)));
  };
  std::vector<std::pair<std::uint64_t, std::int64_t>> hkey(ntmp);
  for (std::uint32_t v : kept) {
    hkey[v] = {geo::hilbert_xy2d(kGrid, quant(tmp_nodes[v].lon_e7, min_lon, max_lon),
                                 quant(tmp_nodes[v].lat_e7, min_lat, max_lat)),
               tmp_nodes[v].osm_id};
  }
  auto rank_by = [&](auto key_less) {
    std::vector<std::uint32_t> order = kept;
    std::sort(order.begin(), order.end(), key_less);
    std::vector<std::uint32_t> rank(ntmp, kNoNode);
    for (std::uint32_t i = 0; i < n; ++i) rank[order[i]] = i;
    return rank;
  };
  const auto hilbert_rank = rank_by([&](std::uint32_t a, std::uint32_t b) { return hkey[a] < hkey[b]; });
  const auto osm_rank = rank_by([&](std::uint32_t a, std::uint32_t b) { return tmp_nodes[a].osm_id < tmp_nodes[b].osm_id; });
  std::vector<std::uint32_t> random_rank(ntmp, kNoNode);
  {
    std::vector<std::uint32_t> perm(n);
    std::iota(perm.begin(), perm.end(), 0u);
    std::mt19937_64 rng(opt.random_seed);
    std::shuffle(perm.begin(), perm.end(), rng);
    for (std::uint32_t i = 0; i < n; ++i) random_rank[kept[i]] = perm[i];
  }
  st.hilbert = measure_locality(hilbert_rank, edges, opt.block_shift);
  st.osm_id_order = measure_locality(osm_rank, edges, opt.block_shift);
  st.random_order = measure_locality(random_rank, edges, opt.block_shift);
  const auto& rank = opt.hilbert_order ? hilbert_rank : osm_rank;
  const auto t4 = Clock::now();
  st.t_order = secs(t3, t4);

  // ---- 7. CSR --------------------------------------------------------------------------------
  CsrGraph& g = res.graph;
  g.n = n;
  g.m = static_cast<std::uint32_t>(edges.size());
  g.block_shift = opt.block_shift;
  g.min_lat_e7 = min_lat;
  g.min_lon_e7 = min_lon;
  g.max_lat_e7 = max_lat;
  g.max_lon_e7 = max_lon;
  g.lat_e7.resize(n);
  g.lon_e7.resize(n);
  g.osm_id.resize(n);
  for (std::uint32_t v : kept) {
    const std::uint32_t id = rank[v];
    g.lat_e7[id] = tmp_nodes[v].lat_e7;
    g.lon_e7[id] = tmp_nodes[v].lon_e7;
    g.osm_id[id] = tmp_nodes[v].osm_id;
  }
  for (auto& e : edges) {
    e.u = rank[e.u];
    e.v = rank[e.v];
  }
  std::sort(edges.begin(), edges.end(), [](const TmpEdge& a, const TmpEdge& b) {
    if (a.u != b.u) return a.u < b.u;
    if (a.v != b.v) return a.v < b.v;
    return a.cost() < b.cost();
  });
  g.first_out.assign(static_cast<std::size_t>(n) + 1, 0);
  g.dst.resize(g.m);
  g.length_m.resize(g.m);
  g.speed_kmph.resize(g.m);
  res.edge_origin.resize(g.m);
  double total_m = 0;
  for (std::uint32_t i = 0; i < g.m; ++i) {
    const auto& e = edges[i];
    ++g.first_out[e.u + 1];
    g.dst[i] = e.v;
    g.length_m[i] = e.length_m;
    g.speed_kmph[i] = static_cast<std::uint8_t>(std::min<std::uint32_t>(e.speed, 255));
    res.edge_origin[i] = e.origin;
    total_m += e.length_m;
  }
  std::partial_sum(g.first_out.begin(), g.first_out.end(), g.first_out.begin());
  g.validate();

  st.nodes = g.n;
  st.edges = g.m;
  st.total_length_km = total_m / 1000.0;
  st.avg_out_degree = g.n ? static_cast<double>(g.m) / g.n : 0;
  st.t_total = secs(t0, Clock::now());
  return res;
}

std::string stats_to_json(const IngestStats& s) {
  auto loc = [](const Locality& l) {
    return fmt::format(R"({{"same_block_frac":{:.4f},"mean_abs_id_gap":{:.1f},"block_pairs_per_1k_edges":{}}})",
                       l.same_block_frac, l.mean_abs_id_gap, l.blocks_touched_per_1k_edges);
  };
  return fmt::format(
      "{{\n"
      R"( "read":{{"osm_nodes":{},"osm_ways":{}}},)" "\n"
      R"( "filter":{{"ways_kept":{},"ways_rejected":{},"ways_missing_location":{},"ways_oneway":{},"ways_with_maxspeed":{},"way_node_refs":{},"distinct_way_nodes":{}}},)" "\n"
      R"( "contract":{{"graph_nodes":{},"edges_raw":{},"self_loops_dropped":{},"parallel_dropped":{}}},)" "\n"
      R"( "scc":{{"components":{},"largest":{},"nodes_dropped":{},"edges_dropped":{}}},)" "\n"
      R"( "final":{{"nodes":{},"edges":{},"total_length_km":{:.1f},"avg_out_degree":{:.3f}}},)" "\n"
      R"( "locality":{{"hilbert":{},"osm_id_order":{},"random_order":{}}},)" "\n"
      R"( "seconds":{{"read":{:.3f},"build":{:.3f},"scc":{:.3f},"order":{:.3f},"total":{:.3f}}})" "\n"
      "}}",
      s.osm_nodes, s.osm_ways, s.ways_kept, s.ways_rejected, s.ways_missing_location, s.ways_oneway,
      s.ways_with_maxspeed, s.way_node_refs, s.distinct_way_nodes, s.graph_nodes, s.edges_raw, s.self_loops_dropped,
      s.parallel_dropped, s.scc_count, s.scc_largest, s.nodes_dropped_scc, s.edges_dropped_scc, s.nodes, s.edges,
      s.total_length_km, s.avg_out_degree, loc(s.hilbert), loc(s.osm_id_order), loc(s.random_order), s.t_read,
      s.t_build, s.t_scc, s.t_order, s.t_total);
}

}  // namespace graphion::ingest
