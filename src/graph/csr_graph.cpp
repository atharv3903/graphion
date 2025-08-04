#include "graph/csr_graph.h"

#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace graphion {

std::uint32_t travel_time_ms(std::uint32_t length_m, std::uint32_t speed_kmph) {
  if (speed_kmph == 0) return UINT32_MAX;  // treated as impassable
  const double t = std::round(static_cast<double>(length_m) * 3600.0 / static_cast<double>(speed_kmph));
  return t < 1.0 ? 1u : static_cast<std::uint32_t>(t);
}

namespace {

constexpr std::array<char, 8> kMagic{'G', 'R', 'P', 'H', 'B', 'I', 'N', '1'};
constexpr std::uint32_t kVersion = 1;

struct Header {
  std::array<char, 8> magic;
  std::uint32_t version;
  std::uint32_t block_shift;
  std::uint32_t n;
  std::uint32_t m;
  std::int32_t min_lat_e7, min_lon_e7, max_lat_e7, max_lon_e7;
  std::uint64_t checksum;
  std::uint64_t reserved;
};
static_assert(sizeof(Header) == 56, "graph.bin header layout changed");

struct Fnv1a {
  std::uint64_t h = 1469598103934665603ULL;
  void add(const void* p, std::size_t len) {
    const auto* b = static_cast<const unsigned char*>(p);
    for (std::size_t i = 0; i < len; ++i) {
      h ^= b[i];
      h *= 1099511628211ULL;
    }
  }
  template <class T>
  void add_vec(const std::vector<T>& v) {
    add(v.data(), v.size() * sizeof(T));
  }
};

template <class T>
void write_vec(std::ofstream& f, const std::vector<T>& v) {
  f.write(reinterpret_cast<const char*>(v.data()), static_cast<std::streamsize>(v.size() * sizeof(T)));
}

template <class T>
void read_vec(std::ifstream& f, std::vector<T>& v, std::size_t count) {
  v.resize(count);
  f.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(count * sizeof(T)));
  if (!f) throw std::runtime_error("graph.bin: truncated payload");
}

}  // namespace

std::uint64_t CsrGraph::checksum() const {
  Fnv1a f;
  f.add_vec(lat_e7);
  f.add_vec(lon_e7);
  f.add_vec(osm_id);
  f.add_vec(first_out);
  f.add_vec(dst);
  f.add_vec(length_m);
  f.add_vec(speed_kmph);
  return f.h;
}

void CsrGraph::validate() const {
  auto fail = [](const std::string& what) { throw std::runtime_error("CsrGraph invalid: " + what); };
  if (lat_e7.size() != n || lon_e7.size() != n || osm_id.size() != n) fail("node array sizes");
  if (first_out.size() != static_cast<std::size_t>(n) + 1) fail("first_out size");
  if (dst.size() != m || length_m.size() != m || speed_kmph.size() != m) fail("edge array sizes");
  if (first_out.front() != 0 || first_out.back() != m) fail("first_out bounds");
  for (std::uint32_t v = 0; v < n; ++v) {
    if (first_out[v] > first_out[v + 1]) fail("first_out not monotone at " + std::to_string(v));
    for (std::uint32_t e = first_out[v]; e < first_out[v + 1]; ++e) {
      if (dst[e] >= n) fail("dst out of range at edge " + std::to_string(e));
      if (dst[e] == v) fail("self loop at node " + std::to_string(v));
      if (speed_kmph[e] == 0) fail("zero speed at edge " + std::to_string(e));
    }
  }
}

void save_graph(const CsrGraph& g, const std::string& path) {
  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  if (!f) throw std::runtime_error("cannot write " + path);
  Header h{};
  h.magic = kMagic;
  h.version = kVersion;
  h.block_shift = g.block_shift;
  h.n = g.n;
  h.m = g.m;
  h.min_lat_e7 = g.min_lat_e7;
  h.min_lon_e7 = g.min_lon_e7;
  h.max_lat_e7 = g.max_lat_e7;
  h.max_lon_e7 = g.max_lon_e7;
  h.checksum = g.checksum();
  f.write(reinterpret_cast<const char*>(&h), sizeof h);
  write_vec(f, g.lat_e7);
  write_vec(f, g.lon_e7);
  write_vec(f, g.osm_id);
  write_vec(f, g.first_out);
  write_vec(f, g.dst);
  write_vec(f, g.length_m);
  write_vec(f, g.speed_kmph);
  if (!f) throw std::runtime_error("write failed: " + path);
}

CsrGraph load_graph(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open " + path);
  Header h{};
  f.read(reinterpret_cast<char*>(&h), sizeof h);
  if (!f || h.magic != kMagic) throw std::runtime_error(path + ": not a graph.bin file");
  if (h.version != kVersion) throw std::runtime_error(path + ": unsupported version");
  CsrGraph g;
  g.n = h.n;
  g.m = h.m;
  g.block_shift = h.block_shift;
  g.min_lat_e7 = h.min_lat_e7;
  g.min_lon_e7 = h.min_lon_e7;
  g.max_lat_e7 = h.max_lat_e7;
  g.max_lon_e7 = h.max_lon_e7;
  read_vec(f, g.lat_e7, g.n);
  read_vec(f, g.lon_e7, g.n);
  read_vec(f, g.osm_id, g.n);
  read_vec(f, g.first_out, static_cast<std::size_t>(g.n) + 1);
  read_vec(f, g.dst, g.m);
  read_vec(f, g.length_m, g.m);
  read_vec(f, g.speed_kmph, g.m);
  if (g.checksum() != h.checksum) throw std::runtime_error(path + ": checksum mismatch (corrupt file)");
  g.validate();
  return g;
}

}  // namespace graphion
