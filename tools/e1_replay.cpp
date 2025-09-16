// e1_replay: replays E1's request streams offline (no server) and counts, per phase, how many requests
// were sent, how many distinct (src,dst) pairs they contained, and how many of those pairs had not
// appeared in an earlier phase. Comparing "distinct" with the server's "routes computed" shows how
// many computations were duplicates: a pair requested again while its first computation was still
// running is computed again, because the route cache has no request coalescing (a cache stampede).
//
// Must mirror measure_stage4.sh's E1 settings and the engine's arrival generator exactly:
//   rate 20/s, 4 threads, warm-up 0, 60 s, Poisson, zipf pool 200 (pool-seed 21, s = 1.0), seeds 7, 8, 9.
#include <cstdint>
#include <cstdio>
#include <random>
#include <set>
#include <string>

#include "loadgen/workload.h"

using namespace graphion::loadgen;

int main(int argc, char** argv) {
  const std::uint32_t nodes = argc > 1 ? static_cast<std::uint32_t>(std::stoul(argv[1])) : 11595;
  const std::uint32_t edges = argc > 2 ? static_cast<std::uint32_t>(std::stoul(argv[2])) : 24662;
  const unsigned threads = 4;
  const double rate = 20, duration_s = 60;
  std::set<std::string> seen;
  for (std::uint64_t seed : {7ULL, 8ULL, 9ULL}) {
    WorkloadConfig c;
    c.kind = WorkloadConfig::Kind::Zipf;
    c.nodes = nodes;
    c.edges = edges;
    c.pool = 200;
    c.pool_seed = 21;
    c.zipf_s = 1.0;
    c.seed = seed;
    std::set<std::string> phase;
    long sent = 0;
    for (unsigned t = 0; t < threads; ++t) {
      std::mt19937_64 rng(seed * 7919 + t);  // engine.cpp: Worker::rng_
      const double lam = rate / threads;
      const auto end = static_cast<std::int64_t>(duration_s * 1e9);
      Workload w(c, t);
      auto gap = [&] { return static_cast<std::int64_t>(std::exponential_distribution<double>(lam)(rng) * 1e9); };
      for (std::int64_t next = gap(); next < end; next += gap()) {
        phase.insert(w.next().wire);
        ++sent;
      }
    }
    long fresh = 0;
    for (const auto& p : phase) fresh += seen.insert(p).second ? 1 : 0;
    std::printf("seed %llu: requests %ld, distinct pairs %zu, pairs not seen in earlier phases %ld\n",
                static_cast<unsigned long long>(seed), sent, phase.size(), fresh);
  }
  return 0;
}
