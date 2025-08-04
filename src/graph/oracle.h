#pragma once
// Reference shortest paths over the in-memory CsrGraph.
//
// Deliberately simple (std::priority_queue, lazy deletion, full arrays) so that it is obviously
// correct. Every optimised search in later stages is tested against it: same costs on random pairs.

#include <cstdint>
#include <vector>

#include "graph/csr_graph.h"

namespace graphion::oracle {

constexpr std::uint64_t kUnreachable = UINT64_MAX;

// Travel time (ms) from src to every node.
std::vector<std::uint64_t> sssp(const CsrGraph& g, std::uint32_t src);

// Travel time from s to t (stops as soon as t is settled). kUnreachable if no path.
std::uint64_t shortest_cost(const CsrGraph& g, std::uint32_t s, std::uint32_t t);

// Nodes reachable from src following edges forward (or backward if `reverse`).
std::vector<bool> reachable(const CsrGraph& g, std::uint32_t src, bool reverse);

}  // namespace graphion::oracle
