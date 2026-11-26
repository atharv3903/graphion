#pragma once
// What the load generator asks for.
//
//   uniform  every request is a fresh random (src, dst) pair: almost never repeats, so it measures
//            the search + adjacency tier
//   zipf     requests are drawn from a fixed pool of K pairs with Zipf-distributed popularity
//            (rank r chosen with probability ~ 1/r^s): a few routes are very popular, like real
//            traffic towards stations and offices; it exercises the route cache
// Optionally a fraction of requests are road updates (POST /v1/edges/{id} with a random speed),
// which bump the route-cache epoch.
//
// Deterministic. Two seeds, deliberately separate:
//   pool_seed  which pairs exist in the Zipf pool (same in every thread and every run that uses it),
//              so a "warm" run can replay the same popular routes as the "cold" run before it
//   seed       the order of requests (each thread has its own stream derived from it); every run
//              against the same server should use a different seed, or a "uniform" run silently
//              replays pairs that an earlier run already put in the route cache

#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace graphion::loadgen {

enum class Op : std::uint8_t { Route = 0, Update = 1 };
constexpr int kOps = 2;
inline const char* op_name(Op o) { return o == Op::Route ? "route" : "update"; }

struct WorkloadConfig {
  enum class Kind { Uniform, Zipf } kind = Kind::Uniform;
  std::uint32_t nodes = 0;          // from GET /v1/graph
  std::uint32_t edges = 0;
  std::size_t pool = 1000;          // zipf: number of distinct pairs
  double zipf_s = 1.0;              // zipf exponent
  double update_fraction = 0.0;     // share of requests that are updates
  std::uint64_t seed = 42;          // request stream
  std::uint64_t pool_seed = 1;      // zipf: identity of the pool
  std::string host = "127.0.0.1";
};

struct Request {
  Op op;
  std::string wire;  // complete HTTP request bytes
};

class Workload {
 public:
  Workload(const WorkloadConfig& cfg, unsigned stream);
  Request next();

  // Exposed for tests.
  std::size_t zipf_rank();
  static std::vector<double> zipf_cdf(std::size_t n, double s);

 private:
  WorkloadConfig cfg_;
  std::mt19937_64 rng_;
  std::vector<std::pair<std::uint32_t, std::uint32_t>> pool_;
  std::vector<double> cdf_;
};

}  // namespace graphion::loadgen
