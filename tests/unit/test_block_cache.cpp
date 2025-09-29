// Stage 5: Block layout, the shared CheckedLru against a reference model, and Dijkstra over the
// block cache vs the in-memory oracle (including caches far smaller than one search's working set).

#include <gtest/gtest.h>

#include <algorithm>
#include <list>
#include <optional>
#include <random>
#include <vector>

#include "cache/block.h"
#include "cache/checked_lru.h"
#include "graph/csr_graph.h"
#include "graph/oracle.h"
#include "search/adjacency.h"
#include "search/dijkstra.h"
#include "service/route_service.h"

using namespace graphion;

namespace {

AdjEdge edge(std::uint32_t dst, std::uint32_t id) { return AdjEdge{dst, 10 + id, 100 + id, id}; }

// Random strongly-connected-enough graph: a ring (so every pair is reachable) plus random chords.
CsrGraph random_graph(std::uint32_t n, std::uint32_t extra_per_node, std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::uint32_t> pick(0, n - 1), len(5, 900), spd(10, 80);
  std::vector<std::vector<std::uint32_t>> out(n);
  for (std::uint32_t v = 0; v < n; ++v) {
    out[v].push_back((v + 1) % n);
    for (std::uint32_t k = 0; k < extra_per_node; ++k) {
      const auto d = pick(rng);
      if (d != v) out[v].push_back(d);
    }
  }
  CsrGraph g;
  g.n = n;
  g.first_out.push_back(0);
  for (std::uint32_t v = 0; v < n; ++v) {
    for (auto d : out[v]) {
      g.dst.push_back(d);
      g.length_m.push_back(len(rng));
      g.speed_kmph.push_back(static_cast<std::uint8_t>(spd(rng)));
    }
    g.first_out.push_back(static_cast<std::uint32_t>(g.dst.size()));
  }
  g.m = static_cast<std::uint32_t>(g.dst.size());
  return g;
}

}  // namespace

// ---------------------------------------------------------------- Block

TEST(Block, OffsetsAndSpansIncludingEdgelessNodes) {
  // Block 1 with 8 nodes per block = nodes 8..15. Nodes 8, 10, 12..15 have no edges.
  std::vector<BlockRow> rows{{9, edge(1, 0)}, {9, edge(2, 1)}, {11, edge(3, 2)}};
  const auto b = Block::build(1, 8, 8, rows);
  EXPECT_EQ(b->id(), 1u);
  EXPECT_EQ(b->edge_count(), 3u);
  EXPECT_TRUE(b->out(8).empty());
  ASSERT_EQ(b->out(9).size(), 2u);
  EXPECT_EQ(b->out(9)[0].dst, 1u);
  EXPECT_EQ(b->out(9)[1].dst, 2u);
  EXPECT_TRUE(b->out(10).empty());
  ASSERT_EQ(b->out(11).size(), 1u);
  EXPECT_EQ(b->out(11)[0].edge_id, 2u);
  for (std::uint32_t v = 12; v < 16; ++v) EXPECT_TRUE(b->out(v).empty());
  EXPECT_TRUE(b->contains(15));
  EXPECT_FALSE(b->contains(16));
  EXPECT_FALSE(b->contains(7));
  // One allocation: header + 9 offsets + 3 edges.
  EXPECT_EQ(b->bytes(), sizeof(Block) + 9 * sizeof(std::uint32_t) + 3 * sizeof(AdjEdge));
}

TEST(Block, RejectsRowsOutOfOrderOrOutsideTheBlock) {
  std::vector<BlockRow> unsorted{{11, edge(1, 0)}, {9, edge(2, 1)}};
  EXPECT_THROW(Block::build(1, 8, 8, unsorted), std::invalid_argument);
  std::vector<BlockRow> outside{{16, edge(1, 0)}};
  EXPECT_THROW(Block::build(1, 8, 8, outside), std::invalid_argument);
  std::vector<BlockRow> below{{7, edge(1, 0)}};
  EXPECT_THROW(Block::build(1, 8, 8, below), std::invalid_argument);
  EXPECT_THROW(Block::build(0, 0, 0, {}), std::invalid_argument);
}

TEST(Block, FromCsrMatchesTheGraphIncludingThePartialLastBlock) {
  const auto g = random_graph(1000, 2, 5);  // 1000 = 7 x 128 + 104: last block is partial
  const std::uint32_t shift = 7;
  ASSERT_EQ(block_count(g.n, shift), 8u);
  for (std::uint32_t b = 0; b < block_count(g.n, shift); ++b) {
    const auto blk = Block::from_csr(g, b, shift);
    EXPECT_EQ(blk->node_count(), b == 7 ? 104u : 128u);
    for (std::uint32_t v = blk->first_node(); v < blk->first_node() + blk->node_count(); ++v) {
      const auto out = blk->out(v);
      ASSERT_EQ(out.size(), g.out_end(v) - g.out_begin(v));
      for (std::uint32_t i = 0; i < out.size(); ++i) {
        const auto e = g.out_begin(v) + i;
        EXPECT_EQ(out[i].dst, g.dst[e]);
        EXPECT_EQ(out[i].cost_ms, g.cost_ms(e));
        EXPECT_EQ(out[i].edge_id, e);
      }
    }
  }
  EXPECT_THROW(Block::from_csr(g, 8, shift), std::out_of_range);
}

// ---------------------------------------------------------------- CheckedLru / BlockCache

TEST(BlockCache, DefaultCapacityIs2048AndBlockIsTheServiceDefault) {
  BlockCache c;
  EXPECT_EQ(c.capacity(), 2048u);
  const RouteServiceConfig cfg;
  EXPECT_EQ(cfg.granularity, AdjGranularity::Block);
  EXPECT_EQ(cfg.adj_entries, 2048u);
  EXPECT_EQ(1u << cfg.block_shift, 128u);  // 2,048 x 128 = 262,144 nodes
}

TEST(CheckedLru, MatchesAReferenceLruModelOnRandomOperations) {
  // Model: std::list of keys, front = most recent. Random get / insert / invalidate on 40 keys with
  // capacity 16; fills always use a fresh ticket, so the epoch check must never reject them.
  CheckedLru<int> c(16);
  std::list<std::uint32_t> model;
  std::mt19937_64 rng(11);
  std::uniform_int_distribution<int> op(0, 9);
  std::uniform_int_distribution<std::uint32_t> key(0, 39);
  auto model_touch = [&](std::uint32_t k) {
    model.remove(k);
    model.push_front(k);
  };
  for (int i = 0; i < 20000; ++i) {
    const auto k = key(rng);
    const bool in_model = std::find(model.begin(), model.end(), k) != model.end();
    const int o = op(rng);
    if (o < 5) {  // get
      const auto v = c.get(k);
      ASSERT_EQ(v != nullptr, in_model) << "step " << i;
      if (v) {
        ASSERT_EQ(*v, static_cast<int>(k));
        model_touch(k);
      }
    } else if (o < 9) {  // insert
      ASSERT_TRUE(c.insert(k, std::make_shared<const int>(static_cast<int>(k)), c.fill_ticket()));
      model_touch(k);
      if (model.size() > 16) model.pop_back();
    } else {  // invalidate
      c.invalidate(k);
      model.remove(k);
    }
    ASSERT_LE(c.stats().size, 16u);
    ASSERT_EQ(c.stats().size, model.size());
  }
}

TEST(CheckedLru, OldTicketIsRejectedOnlyForTheInvalidatedKeysStripe) {
  CheckedLru<int> c(8);
  const auto t = c.fill_ticket();
  c.invalidate(5);
  EXPECT_FALSE(c.insert(5, std::make_shared<const int>(5), t));          // read began before the invalidation
  EXPECT_FALSE(c.insert(5 + 1024, std::make_shared<const int>(5), t));   // same stripe: needless reject, never stale
  EXPECT_TRUE(c.insert(6, std::make_shared<const int>(6), t));           // other key: accepted
  EXPECT_TRUE(c.insert(5, std::make_shared<const int>(5), c.fill_ticket()));
  EXPECT_EQ(c.stats().stale_rejects, 2u);
}

// ---------------------------------------------------------------- BlockAdjacency + Dijkstra

namespace {

struct BlockRun {
  std::uint32_t cost = 0, loads = 0, touched = 0;
  bool found = false;
};

BlockRun route_over_blocks(const CsrGraph& g, BlockCache& cache, std::uint32_t shift, std::uint32_t s, std::uint32_t t) {
  BlockAdjacency adj(cache, [&](std::uint32_t b) { return Block::from_csr(g, b, shift); }, shift);
  const auto r = dijkstra(g.n, s, t, adj);
  return {r.cost_ms, adj.counters.misses, adj.counters.units_touched, r.found};
}

}  // namespace

TEST(BlockAdjacency, DijkstraMatchesOracleWithLargeAndTinyCaches) {
  const auto g = random_graph(3000, 2, 21);
  const std::uint32_t shift = 5;  // 32 nodes per block -> 94 blocks
  BlockCache big(4096), tiny(2);
  std::mt19937_64 rng(3);
  std::uniform_int_distribution<std::uint32_t> pick(0, g.n - 1);
  for (int i = 0; i < 200; ++i) {
    const auto s = pick(rng), t = pick(rng);
    const auto expect = oracle::shortest_cost(g, s, t);
    const auto a = route_over_blocks(g, big, shift, s, t);
    const auto b = route_over_blocks(g, tiny, shift, s, t);
    ASSERT_TRUE(a.found && b.found);
    ASSERT_EQ(a.cost, expect) << s << "->" << t;
    ASSERT_EQ(b.cost, expect) << s << "->" << t << " (tiny cache)";
  }
}

TEST(BlockAdjacency, LoadsEqualUnitsTouchedWhenTheCacheIsLargeAndExceedThemWhenItThrashes) {
  const auto g = random_graph(3000, 2, 22);
  const std::uint32_t shift = 5;
  // Cold, large cache: each touched block is loaded exactly once.
  BlockCache big(4096);
  const auto a = route_over_blocks(g, big, shift, 0, 1500);
  EXPECT_GT(a.touched, 1u);
  EXPECT_EQ(a.loads, a.touched);
  // Cold, 1-entry cache: blocks are evicted while still needed and reloaded (refetch > 1).
  BlockCache one(1);
  const auto b = route_over_blocks(g, one, shift, 0, 1500);
  EXPECT_EQ(b.touched, a.touched);  // same search, same blocks needed
  EXPECT_GT(b.loads, b.touched);
  EXPECT_EQ(b.cost, a.cost);
}

TEST(BlockAdjacency, PerNodeSourceTouchesEachSettledNodeOnce) {
  const auto g = random_graph(500, 2, 23);
  AdjCache cache(10000);
  CachingAdjacency adj(cache, [&](std::uint32_t v) {
    AdjList l;
    for (auto e = g.out_begin(v); e < g.out_end(v); ++e) l.push_back(AdjEdge{g.dst[e], g.cost_ms(e), g.length_m[e], e});
    return l;
  });
  SearchStats st;
  const auto r = dijkstra(g.n, 0, 250, adj, &st);
  ASSERT_TRUE(r.found);
  // Dijkstra looks up each settled node once (the destination is popped but not expanded).
  EXPECT_EQ(adj.counters.lookups, st.settled - 1);
  EXPECT_EQ(adj.counters.units_touched, adj.counters.lookups);
  EXPECT_EQ(adj.counters.misses, adj.counters.lookups);  // cold cache
}
