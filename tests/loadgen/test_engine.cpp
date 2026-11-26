// Validates the load generator against a stub server with known behaviour, before trusting any number
// it produces about graphion:
//   * open loop hits the requested rate and measures a known service time;
//   * a server stall is visible in open-loop response times (coordinated-omission correction) but
//     hidden from closed-loop measurements and from open-loop *service* times;
//   * closed loop with think time runs at the rate the think time implies;
//   * HTTP errors are classified per operation.

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "loadgen/engine.h"

using namespace graphion::loadgen;
using Clock = std::chrono::steady_clock;

namespace {

// Thread-per-connection HTTP stub. Responds after `delay`; during [stall_from, stall_to) it holds every
// response until stall_to. POST requests get 503 (to test error classification).
class StubServer {
 public:
  explicit StubServer(std::chrono::microseconds delay) : delay_(delay) {
    lfd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    const int one = 1;
    ::setsockopt(lfd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;  // ephemeral
    ::bind(lfd_, reinterpret_cast<sockaddr*>(&a), sizeof a);
    ::listen(lfd_, 256);
    socklen_t len = sizeof a;
    ::getsockname(lfd_, reinterpret_cast<sockaddr*>(&a), &len);
    port_ = ntohs(a.sin_port);
    acceptor_ = std::thread([this] { accept_loop(); });
  }
  ~StubServer() {
    stop_ = true;
    ::shutdown(lfd_, SHUT_RDWR);
    ::close(lfd_);
    acceptor_.join();
    std::lock_guard lk(mu_);
    for (int fd : fds_) ::shutdown(fd, SHUT_RDWR);
    for (auto& t : conns_) t.join();
  }
  std::uint16_t port() const { return port_; }
  void stall(Clock::time_point from, Clock::time_point to) {
    stall_from_ = from.time_since_epoch().count();
    stall_to_ = to.time_since_epoch().count();
  }
  std::uint64_t served() const { return served_.load(); }

 private:
  void accept_loop() {
    while (!stop_) {
      const int fd = ::accept(lfd_, nullptr, nullptr);
      if (fd < 0) return;
      std::lock_guard lk(mu_);
      fds_.push_back(fd);
      conns_.emplace_back([this, fd] { serve(fd); });
    }
  }
  void serve(int fd) {
    std::string buf;
    char tmp[4096];
    for (;;) {
      std::size_t end;
      while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
        const auto n = ::recv(fd, tmp, sizeof tmp, 0);
        if (n <= 0) {
          ::close(fd);
          return;
        }
        buf.append(tmp, static_cast<std::size_t>(n));
      }
      const bool post = buf.rfind("POST", 0) == 0;
      std::size_t body = 0;
      if (auto p = buf.find("Content-Length: "); p != std::string::npos && p < end) body = std::stoul(buf.substr(p + 16));
      while (buf.size() < end + 4 + body) {
        const auto n = ::recv(fd, tmp, sizeof tmp, 0);
        if (n <= 0) {
          ::close(fd);
          return;
        }
        buf.append(tmp, static_cast<std::size_t>(n));
      }
      buf.erase(0, end + 4 + body);
      std::this_thread::sleep_for(delay_);
      for (;;) {  // hold responses during a stall
        const auto now = Clock::now().time_since_epoch().count();
        if (now < stall_from_.load() || now >= stall_to_.load()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      const std::string b = post ? "no" : "{\"cache\":\"route_hit\"}";
      const std::string resp = std::string(post ? "HTTP/1.1 503 Service Unavailable" : "HTTP/1.1 200 OK") +
                               "\r\nContent-Length: " + std::to_string(b.size()) + "\r\n\r\n" + b;
      if (::send(fd, resp.data(), resp.size(), MSG_NOSIGNAL) < 0) {
        ::close(fd);
        return;
      }
      ++served_;
    }
  }

  std::chrono::microseconds delay_;
  int lfd_ = -1;
  std::uint16_t port_ = 0;
  std::atomic<bool> stop_{false};
  std::atomic<std::int64_t> stall_from_{0}, stall_to_{0};
  std::atomic<std::uint64_t> served_{0};
  std::thread acceptor_;
  std::mutex mu_;
  std::vector<int> fds_;
  std::vector<std::thread> conns_;
};

EngineConfig base(std::uint16_t port) {
  EngineConfig c;
  c.port = port;
  c.workload.nodes = 1000;
  c.workload.edges = 1000;
  c.warmup_s = 0.5;
  c.timeout_s = 5;
  return c;
}

double ms(std::uint64_t ns) { return static_cast<double>(ns) / 1e6; }

}  // namespace

TEST(LoadgenEngine, OpenLoopHitsTargetRateAndMeasuresServiceTime) {
  StubServer s(std::chrono::microseconds(2000));
  auto c = base(s.port());
  c.mode = EngineConfig::Mode::Open;
  c.arrival = EngineConfig::Arrival::Constant;
  c.rate = 400;
  c.threads = 2;
  c.conns_per_thread = 16;
  c.duration_s = 2.0;
  const auto r = run_engine(c);
  EXPECT_NEAR(static_cast<double>(r.scheduled), 800.0, 4.0);  // 400/s x 2 s
  EXPECT_EQ(r.completed, r.scheduled);
  const auto& h = r.ops[0].response;
  EXPECT_GE(ms(h.percentile(50)), 2.0);   // can't be faster than the server's 2 ms
  EXPECT_LE(ms(h.percentile(50)), 8.0);   // generous: loopback + sleep granularity (+ sanitizers)
  EXPECT_EQ(r.route_cache_hits, r.completed);
}

TEST(LoadgenEngine, PoissonArrivalsHaveTheTargetMeanRate) {
  // Poisson counts vary (sd = sqrt(mean)); check the mean over several seeds instead of one run.
  // Added after stage 4's first experiment run showed 19 requests at 1/s x 30 s: correct but unlucky,
  // and identical at every step because the seed never changed (verified by an offline replay).
  StubServer s(std::chrono::microseconds(200));
  double total = 0;
  const int runs = 4;
  for (int i = 0; i < runs; ++i) {
    auto c = base(s.port());
    c.mode = EngineConfig::Mode::Open;
    c.arrival = EngineConfig::Arrival::Poisson;
    c.rate = 1000;
    c.threads = 2;
    c.conns_per_thread = 16;
    c.warmup_s = 0.2;
    c.duration_s = 1.0;
    c.workload.seed = 100 + static_cast<std::uint64_t>(i);
    const auto r = run_engine(c);
    EXPECT_EQ(r.completed, r.scheduled);
    total += static_cast<double>(r.scheduled);
  }
  // Expected 4,000; sd = sqrt(4000) ~ 63. Tolerance 5 sd.
  EXPECT_NEAR(total, 1000.0 * runs, 320.0);
}

TEST(LoadgenEngine, StallIsVisibleOpenLoopButHiddenClosedLoop) {
  // Server: 1 ms per request; one 400 ms stall during the measurement window.
  auto run_with_stall = [](EngineConfig::Mode mode) {
    StubServer s(std::chrono::microseconds(1000));
    auto c = base(s.port());
    c.mode = mode;
    c.rate = 300;
    c.threads = 1;
    c.conns_per_thread = 4;
    c.duration_s = 2.5;
    // The engine starts 0.3 s after run_engine() is called; warm-up 0.5 s; stall at +1.6 s .. +2.0 s.
    const auto t0 = Clock::now();
    s.stall(t0 + std::chrono::milliseconds(1600), t0 + std::chrono::milliseconds(2000));
    return run_engine(c);
  };
  const auto open = run_with_stall(EngineConfig::Mode::Open);
  const auto closed = run_with_stall(EngineConfig::Mode::Closed);

  const double open_p99 = ms(open.ops[0].response.percentile(99));
  const double open_service_p99 = ms(open.ops[0].service.percentile(99));
  const double closed_p99 = ms(closed.ops[0].response.percentile(99));
  RecordProperty("open_p99_ms", static_cast<int>(open_p99));
  RecordProperty("open_service_p99_ms", static_cast<int>(open_service_p99));
  RecordProperty("closed_p99_ms", static_cast<int>(closed_p99));

  // ~120 of ~750 open-loop requests were scheduled during the stall and waited up to 400 ms.
  EXPECT_GE(open_p99, 250.0);
  // Only the 4 requests in flight at the start of the stall saw it as service time: < 1% of requests.
  EXPECT_LT(open_service_p99, open_p99 / 3);
  // Closed loop: during the stall the 4 connections simply stop sending; thousands of fast requests
  // dominate, so the stall disappears from p99. This is coordinated omission.
  EXPECT_LT(closed_p99, open_p99 / 10);
  EXPECT_GT(closed.completed, open.completed * 3);  // and it reports a much higher throughput
}

TEST(LoadgenEngine, ClosedLoopThinkTimeSetsRate) {
  StubServer s(std::chrono::microseconds(0));
  auto c = base(s.port());
  c.mode = EngineConfig::Mode::Closed;
  c.threads = 1;
  c.conns_per_thread = 2;
  c.think_ms = 50;
  c.duration_s = 2.0;
  const auto r = run_engine(c);
  // 2 connections, one request per ~50 ms each -> ~40 req/s -> ~80 in 2 s.
  EXPECT_NEAR(static_cast<double>(r.completed), 80.0, 20.0);
}

TEST(LoadgenEngine, ErrorsAreClassifiedPerOperation) {
  StubServer s(std::chrono::microseconds(100));
  auto c = base(s.port());
  c.mode = EngineConfig::Mode::Open;
  c.rate = 300;
  c.threads = 1;
  c.conns_per_thread = 8;
  c.duration_s = 1.5;
  c.workload.update_fraction = 0.5;  // stub answers POST with 503
  const auto r = run_engine(c);
  EXPECT_GT(r.ops[1].http_5xx, 100u);
  EXPECT_EQ(r.ops[1].ok, 0u);
  EXPECT_EQ(r.ops[0].http_5xx, 0u);
  EXPECT_GT(r.ops[0].ok, 100u);
  EXPECT_EQ(r.conn_errors + r.parse_errors + r.timeouts, 0u);
}
