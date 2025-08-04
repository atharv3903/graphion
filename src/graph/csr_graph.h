#pragma once
// CsrGraph: the road graph in Compressed Sparse Row form.
//
//   first_out[v] .. first_out[v+1]-1   are the indices of v's outgoing edges
//   dst[e], length_m[e], speed_kmph[e] describe edge e
//
// Why CSR: all of a node's edges are contiguous, the whole graph is a handful of flat arrays
// (no per-node allocations, cache-friendly scans), and edge e's index doubles as its stable id.
// The same layout is used for cache blocks from stage 5 on.
//
// This in-memory copy is the *reference* (oracle) used by tests and tools. The server reads the
// graph from MySQL, which remains the system of record for the mutable graph.
//
// graph.bin file format (little-endian):
//   Header (56 bytes): magic "GRPHBIN1", u32 version=1, u32 block_shift, u32 n, u32 m,
//                      i32 min_lat_e7, i32 min_lon_e7, i32 max_lat_e7, i32 max_lon_e7,
//                      u64 checksum (FNV-1a 64 of the payload), u64 reserved
//   Payload: i32 lat_e7[n], i32 lon_e7[n], i64 osm_id[n], u32 first_out[n+1],
//            u32 dst[m], u32 length_m[m], u8 speed_kmph[m]

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace graphion {

constexpr std::uint32_t kNoNode = UINT32_MAX;

// Travel time in milliseconds for `length_m` metres at `speed_kmph`:
// t[s] = length / (speed * 1000/3600)  =>  t[ms] = length * 3600 / speed. Rounded, at least 1 ms.
std::uint32_t travel_time_ms(std::uint32_t length_m, std::uint32_t speed_kmph);

struct CsrGraph {
  std::uint32_t n = 0;  // nodes
  std::uint32_t m = 0;  // directed edges
  std::uint32_t block_shift = 7;  // block = node_id >> block_shift (128 nodes) — used from stage 5
  std::int32_t min_lat_e7 = 0, min_lon_e7 = 0, max_lat_e7 = 0, max_lon_e7 = 0;

  std::vector<std::int32_t> lat_e7, lon_e7;
  std::vector<std::int64_t> osm_id;
  std::vector<std::uint32_t> first_out;  // size n + 1
  std::vector<std::uint32_t> dst;
  std::vector<std::uint32_t> length_m;
  std::vector<std::uint8_t> speed_kmph;

  std::uint32_t out_begin(std::uint32_t v) const { return first_out[v]; }
  std::uint32_t out_end(std::uint32_t v) const { return first_out[v + 1]; }
  std::uint32_t cost_ms(std::uint32_t e) const { return travel_time_ms(length_m[e], speed_kmph[e]); }

  // Structural checks (sizes, monotone offsets, dst in range, no self loops, positive speeds).
  // Throws std::runtime_error describing the first violation.
  void validate() const;

  std::uint64_t checksum() const;  // FNV-1a 64 over the payload arrays
};

void save_graph(const CsrGraph& g, const std::string& path);
CsrGraph load_graph(const std::string& path);  // verifies magic, version, sizes and checksum

}  // namespace graphion
