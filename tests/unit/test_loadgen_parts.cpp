// Load-generator building blocks: histogram, HTTP response parser, workload.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <random>
#include <set>
#include <string>

#include "loadgen/histogram.h"
#include "loadgen/http.h"
#include "loadgen/workload.h"

using namespace graphion::loadgen;

// ---------------------------------------------------------------- Histogram

TEST(Histogram, BucketMappingIsMonotoneAndContiguous) {
  Histogram h(8);
  std::size_t prev = 0;
  for (std::uint64_t v = 0; v < 1'000'000; v += (v < 4096 ? 1 : 997)) {
    const auto i = h.index_of(v);
    ASSERT_GE(i, prev) << v;
    ASSERT_LE(h.lowest_in(i), v);
    ASSERT_GE(h.highest_in(i), v);
    prev = i;
  }
  // Adjacent buckets tile the number line with no gaps.
  for (std::size_t i = 0; i + 1 < 3000; ++i) ASSERT_EQ(h.highest_in(i) + 1, h.lowest_in(i + 1)) << i;
}

TEST(Histogram, RelativeErrorBoundedByPrecision) {
  Histogram h(8);  // 128 sub-buckets per octave -> <= 1/128
  std::mt19937_64 rng(1);
  for (int k = 0; k < 100000; ++k) {
    const std::uint64_t v = rng() >> (rng() % 60);
    const auto i = h.index_of(v);
    const double width = static_cast<double>(h.highest_in(i) - h.lowest_in(i));
    ASSERT_LE(width, std::max(1.0, static_cast<double>(v) / 128.0 + 1));
  }
}

TEST(Histogram, PercentilesAgainstExactSamples) {
  Histogram h(8);
  std::vector<std::uint64_t> v;
  std::mt19937_64 rng(2);
  std::lognormal_distribution<double> d(13.0, 1.0);  // ~0.4 ms median in ns, heavy tail
  for (int i = 0; i < 200000; ++i) {
    const auto x = static_cast<std::uint64_t>(d(rng));
    v.push_back(x);
    h.record(x);
  }
  std::sort(v.begin(), v.end());
  for (double p : {50.0, 90.0, 99.0, 99.9}) {
    const auto exact = v[static_cast<std::size_t>(std::ceil(p / 100 * v.size())) - 1];
    const auto est = h.percentile(p);
    EXPECT_GE(est, exact);                                           // never under-reports
    EXPECT_LE(static_cast<double>(est), static_cast<double>(exact) * 1.0079 + 1);  // within one bucket
  }
  EXPECT_EQ(h.percentile(100), v.back());
  EXPECT_EQ(h.min(), v.front());
}

TEST(Histogram, MergeEqualsRecordingEverything) {
  Histogram a(8), b(8), all(8);
  for (std::uint64_t i = 1; i < 5000; ++i) {
    (i % 2 ? a : b).record(i * 37);
    all.record(i * 37);
  }
  a.merge(b);
  EXPECT_EQ(a.count(), all.count());
  for (double p : {1.0, 50.0, 99.0}) EXPECT_EQ(a.percentile(p), all.percentile(p));
  Histogram other(6);
  EXPECT_THROW(a.merge(other), std::invalid_argument);
}

// ---------------------------------------------------------------- HTTP parser

namespace {
const std::string kResp1 = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\ncontent-length: 13\r\n\r\n{\"found\":true}";
const std::string kResp2 = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 2\r\nConnection: close\r\n\r\nno";
}  // namespace

TEST(HttpParser, ParsesWholeResponse) {
  // kResp1 declares 13 bytes but the body is 14: the parser must take exactly 13 and keep the rest.
  ResponseParser p;
  ASSERT_EQ(p.feed(kResp1), ResponseParser::State::Complete);
  auto r = p.take();
  EXPECT_EQ(r.status, 200);
  EXPECT_EQ(r.body, "{\"found\":true");
  EXPECT_TRUE(r.keep_alive);
}

TEST(HttpParser, ArbitraryFragmentationAndBackToBackResponses) {
  const std::string stream = kResp2 + "HTTP/1.1 204 No Content\r\n\r\n" + kResp2;
  std::mt19937 rng(3);
  for (int trial = 0; trial < 200; ++trial) {
    ResponseParser p;
    std::vector<int> statuses;
    std::size_t pos = 0;
    while (pos < stream.size()) {
      const std::size_t len = std::min<std::size_t>(stream.size() - pos, 1 + rng() % 9);
      auto st = p.feed(std::string_view(stream).substr(pos, len));
      pos += len;
      while (st == ResponseParser::State::Complete) {
        auto r = p.take();
        statuses.push_back(r.status);
        if (r.status == 503) {
          EXPECT_EQ(r.body, "no");
          EXPECT_FALSE(r.keep_alive);
        }
        st = p.poll();
      }
      ASSERT_NE(st, ResponseParser::State::Error) << p.error();
    }
    EXPECT_EQ(statuses, (std::vector<int>{503, 204, 503}));
  }
}

TEST(HttpParser, RejectsWhatItCannotHandle) {
  ResponseParser a;
  EXPECT_EQ(a.feed("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n"), ResponseParser::State::Error);
  ResponseParser b;
  EXPECT_EQ(b.feed("HTTP/1.1 200 OK\r\nServer: x\r\n\r\nbody"), ResponseParser::State::Error);  // no length
  ResponseParser c;
  EXPECT_EQ(c.feed("garbage\r\n\r\n"), ResponseParser::State::Error);
  ResponseParser d;
  EXPECT_EQ(d.feed("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nab"), ResponseParser::State::NeedMore);
}

TEST(HttpParser, RequestBuilders) {
  EXPECT_EQ(build_get("h", "/x?a=1"), "GET /x?a=1 HTTP/1.1\r\nHost: h\r\nConnection: keep-alive\r\n\r\n");
  const auto post = build_post_json("h", "/e/1", "{\"a\":1}");
  EXPECT_NE(post.find("Content-Length: 7\r\n\r\n{\"a\":1}"), std::string::npos);
}

// ---------------------------------------------------------------- Workload

TEST(Workload, UniformIsInRangeAndNeverSelfLoop) {
  WorkloadConfig c;
  c.nodes = 50;
  c.edges = 100;
  Workload w(c, 0);
  for (int i = 0; i < 2000; ++i) {
    const auto r = w.next();
    ASSERT_EQ(r.op, Op::Route);
    unsigned s = 0, t = 0;
    ASSERT_EQ(std::sscanf(r.wire.c_str(), "GET /v1/route?src=%u&dst=%u", &s, &t), 2);
    ASSERT_LT(s, 50u);
    ASSERT_LT(t, 50u);
    ASSERT_NE(s, t);
  }
}

TEST(Workload, ZipfIsSkewedAndSamePoolInEveryThread) {
  WorkloadConfig c;
  c.kind = WorkloadConfig::Kind::Zipf;
  c.nodes = 10000;
  c.edges = 1;
  c.pool = 1000;
  c.zipf_s = 1.0;
  Workload a(c, 0), b(c, 1);
  std::map<std::size_t, int> freq;
  for (int i = 0; i < 100000; ++i) ++freq[a.zipf_rank()];
  // P(rank 0) = 1/H_1000 ~ 0.1336; P(rank 9) ~ 0.0134: ten times rarer.
  EXPECT_NEAR(freq[0] / 100000.0, 0.1336, 0.01);
  EXPECT_NEAR(static_cast<double>(freq[0]) / freq[9], 10.0, 1.5);
  // Same pool: the most popular request is the same pair for both threads.
  std::set<std::string> top_a, top_b;
  for (int i = 0; i < 2000; ++i) {
    top_a.insert(a.next().wire);
    top_b.insert(b.next().wire);
  }
  std::vector<std::string> common;
  std::set_intersection(top_a.begin(), top_a.end(), top_b.begin(), top_b.end(), std::back_inserter(common));
  EXPECT_GT(common.size(), 50u);
}

TEST(Workload, PoolSeedFixesThePoolStreamSeedOnlyTheOrder) {
  // The stage 4 "warm" run used a different seed and therefore a different pool: not warm at all.
  WorkloadConfig c;
  c.kind = WorkloadConfig::Kind::Zipf;
  c.nodes = 10000;
  c.edges = 1;
  c.pool = 50;
  auto draw = [](WorkloadConfig cfg, std::vector<std::string>& seq) {
    Workload w(cfg, 0);
    std::set<std::string> pairs;
    for (int i = 0; i < 5000; ++i) {
      seq.push_back(w.next().wire);
      pairs.insert(seq.back());
    }
    return pairs;
  };
  std::vector<std::string> s1, s2, s3;
  c.pool_seed = 11;
  c.seed = 1;
  const auto p1 = draw(c, s1);
  c.seed = 2;  // same pool, different order
  const auto p2 = draw(c, s2);
  c.pool_seed = 12;  // different pool
  const auto p3 = draw(c, s3);
  EXPECT_EQ(p1, p2);  // every one of the 50 pairs appears in 5,000 draws (rarest ~0.4% each)
  EXPECT_EQ(p1.size(), 50u);
  EXPECT_NE(s1, s2);
  std::vector<std::string> common;
  std::set_intersection(p1.begin(), p1.end(), p3.begin(), p3.end(), std::back_inserter(common));
  EXPECT_LT(common.size(), 3u);  // two random pools of 50 among 10^8 pairs: essentially disjoint
}

TEST(Workload, EmptyZipfPoolIsRejected) {
  // Found by GCC -O2 -Wnull-dereference: zipf_cdf(0) used to call back() on an empty vector.
  EXPECT_THROW(Workload::zipf_cdf(0, 1.0), std::invalid_argument);
  WorkloadConfig c;
  c.kind = WorkloadConfig::Kind::Zipf;
  c.nodes = 10;
  c.edges = 10;
  c.pool = 0;
  EXPECT_THROW({ Workload w(c, 0); }, std::invalid_argument);
}

TEST(Workload, UpdateFraction) {
  WorkloadConfig c;
  c.nodes = 100;
  c.edges = 200;
  c.update_fraction = 0.2;
  Workload w(c, 3);
  int updates = 0;
  for (int i = 0; i < 20000; ++i) {
    const auto r = w.next();
    if (r.op == Op::Update) {
      ++updates;
      ASSERT_EQ(r.wire.rfind("POST /v1/edges/", 0), 0u);
    }
  }
  EXPECT_NEAR(updates / 20000.0, 0.2, 0.015);
}
