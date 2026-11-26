#pragma once
// Strongly connected components with Tarjan's algorithm, written iteratively.
//
// A recursive Tarjan would recurse once per node along a path; road graphs have paths of
// tens of thousands of nodes, which can overflow the default 8 MB thread stack. The iterative
// version keeps its own explicit stack of (node, next-edge) frames.

#include <cstdint>
#include <vector>

namespace graphion::ingest {

struct SccResult {
  std::vector<std::uint32_t> component;  // component id per node (0..count-1)
  std::uint32_t count = 0;
  std::vector<std::uint32_t> sizes;      // size per component id
  std::uint32_t largest = 0;             // id of the largest component
};

// Graph given in CSR form: edges of u are dst[first_out[u] .. first_out[u+1]).
SccResult tarjan_scc(std::uint32_t n, const std::vector<std::uint32_t>& first_out,
                     const std::vector<std::uint32_t>& dst);

}  // namespace graphion::ingest
