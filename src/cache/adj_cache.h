#pragma once
// Tier-2 adjacency cache, per-node granularity: node -> outgoing edges, LRU, default 2,048 entries
// (the resume's number), single mutex — the Go v1 design, kept as the baseline and selectable with
// --adj-granularity=node. Implementation and the stale-fill fix (#2): cache/checked_lru.h.

#include "cache/checked_lru.h"
#include "store/graph_store.h"

namespace graphion {

using AdjCache = CheckedLru<AdjList>;

}  // namespace graphion
