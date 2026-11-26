#include "ingest/export.h"

#include <fmt/format.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <numeric>
#include <stdexcept>

namespace graphion::ingest {

namespace {
struct FileCloser {
  void operator()(std::FILE* f) const { std::fclose(f); }
};
using File = std::unique_ptr<std::FILE, FileCloser>;

File open_out(const std::string& path) {
  File f(std::fopen(path.c_str(), "w"));
  if (!f) throw std::runtime_error("cannot write " + path);
  return f;
}
}  // namespace

void write_nodes_tsv(const CsrGraph& g, const std::string& path) {
  auto f = open_out(path);
  for (std::uint32_t v = 0; v < g.n; ++v) {
    fmt::print(f.get(), "{}\t{}\t{}\t{}\n", v, g.osm_id[v], g.lat_e7[v], g.lon_e7[v]);
  }
}

void write_edges_tsv(const CsrGraph& g, const std::string& path) {
  auto f = open_out(path);
  for (std::uint32_t u = 0; u < g.n; ++u) {
    std::uint32_t seq = 0;
    for (std::uint32_t e = g.out_begin(u); e < g.out_end(u); ++e, ++seq) {
      fmt::print(f.get(), "{}\t{}\t{}\t{}\t{}\t{}\t{}\t0\n", u, seq, g.dst[e], e, g.length_m[e], g.speed_kmph[e],
                 g.speed_kmph[e]);
    }
  }
}

void write_edges_v1_tsv(const CsrGraph& g, const std::vector<std::uint64_t>& origin, const std::string& path) {
  // Recover each edge's source node, then emit in original OSM way order.
  std::vector<std::uint32_t> src(g.m);
  for (std::uint32_t u = 0; u < g.n; ++u)
    for (std::uint32_t e = g.out_begin(u); e < g.out_end(u); ++e) src[e] = u;
  std::vector<std::uint32_t> order(g.m);
  std::iota(order.begin(), order.end(), 0u);
  std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return origin[a] < origin[b]; });
  auto f = open_out(path);
  for (std::uint32_t e : order) {
    fmt::print(f.get(), "{}\t{}\t{}\t{}\t0\n", g.osm_id[src[e]], g.osm_id[g.dst[e]], g.length_m[e], g.speed_kmph[e]);
  }
}

}  // namespace graphion::ingest
