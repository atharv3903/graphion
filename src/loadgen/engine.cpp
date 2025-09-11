#include "loadgen/engine.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
#include <random>
#include <stdexcept>
#include <thread>

#include "loadgen/http.h"

namespace graphion::loadgen {

namespace {

std::int64_t now_ns() {
  timespec ts;
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

int connect_to(const std::string& host, std::uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1 ||
      ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
    ::close(fd);
    return -1;
  }
  const int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);  // small requests: no Nagle delay
  ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
  return fd;
}

struct Conn {
  int fd = -1;
  bool busy = false;
  std::string out;
  std::size_t out_off = 0;
  bool want_write = false;
  ResponseParser parser;
  Op op = Op::Route;
  std::int64_t scheduled_ns = 0, sent_ns = 0;
  bool measured = false;
  std::int64_t ready_at_ns = 0;  // closed loop: earliest next send (think time)
};

struct Pending {
  Request req;
  std::int64_t scheduled_ns;
};

class Worker {
 public:
  Worker(const EngineConfig& cfg, unsigned index, std::int64_t start_ns)
      : cfg_(cfg), idx_(index), wl_(cfg.workload, index), rng_(cfg.workload.seed * 7919 + index) {
    start_ns_ = start_ns;
    measure_start_ns_ = start_ns + static_cast<std::int64_t>(cfg.warmup_s * 1e9);
    end_ns_ = measure_start_ns_ + static_cast<std::int64_t>(cfg.duration_s * 1e9);
    rate_ = cfg.rate / cfg.threads;
    timeout_ns_ = static_cast<std::int64_t>(cfg.timeout_s * 1e9);
    res_.duration_s = cfg.duration_s;
    const std::size_t seconds = static_cast<std::size_t>(cfg.duration_s) + 1;
    res_.timeline.resize(seconds);
  }

  void connect_all() {
    ep_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (ep_ < 0) throw std::runtime_error("epoll_create1 failed");
    conns_.resize(cfg_.conns_per_thread);
    for (std::size_t i = 0; i < conns_.size(); ++i) {
      if (!open_conn(i)) throw std::runtime_error("cannot connect to " + cfg_.host + ":" + std::to_string(cfg_.port));
      idle_.push_back(i);
    }
  }

  EngineResult run() {
    // Open loop: first arrival. Constant spacing is phase-shifted per thread so threads interleave.
    if (cfg_.mode == EngineConfig::Mode::Open) {
      next_ns_ = start_ns_ + (cfg_.arrival == EngineConfig::Arrival::Constant
                                  ? static_cast<std::int64_t>(1e9 / rate_ * idx_ / cfg_.threads)
                                  : gap());
    }
    std::vector<epoll_event> events(conns_.size());
    std::int64_t last_timeout_scan = 0;
    for (;;) {
      std::int64_t now = now_ns();
      schedule_until(now);
      dispatch(now);

      const bool past_end = now >= end_ns_;
      std::size_t busy = conns_.size() - idle_.size() - dead_;
      if (past_end && backlog_.empty() && busy == 0) break;
      if (past_end && now >= end_ns_ + timeout_ns_) {  // drain limit reached
        for (auto& p : backlog_)
          if (is_measured(p.scheduled_ns)) ++res_.unfinished;
        for (auto& c : conns_)
          if (c.busy && c.measured) ++res_.unfinished;
        break;
      }

      // Sleep until the next scheduled send, the next think-time expiry, or 10 ms (timeout scan).
      std::int64_t wake = now + 10'000'000;
      if (cfg_.mode == EngineConfig::Mode::Open && next_ns_ < end_ns_) wake = std::min(wake, next_ns_);
      if (cfg_.mode == EngineConfig::Mode::Closed && !past_end)
        for (std::size_t i : idle_) wake = std::min(wake, conns_[i].ready_at_ns);
      if (!backlog_.empty() && !idle_.empty()) wake = now;  // more work can be dispatched right away
      const std::int64_t wait = std::max<std::int64_t>(0, wake - now);
      timespec ts{static_cast<time_t>(wait / 1'000'000'000), static_cast<long>(wait % 1'000'000'000)};
      const int n = ::epoll_pwait2(ep_, events.data(), static_cast<int>(events.size()), &ts, nullptr);
      for (int k = 0; k < n; ++k) handle(static_cast<std::size_t>(events[static_cast<std::size_t>(k)].data.u64),
                                         events[static_cast<std::size_t>(k)].events);

      now = now_ns();
      if (now - last_timeout_scan > 10'000'000) {
        last_timeout_scan = now;
        for (std::size_t i = 0; i < conns_.size(); ++i) {
          Conn& c = conns_[i];
          if (c.busy && now - c.sent_ns > timeout_ns_) {
            if (c.measured) ++res_.timeouts;
            reconnect(i);
          }
        }
      }
    }
    for (auto& c : conns_)
      if (c.fd >= 0) ::close(c.fd);
    ::close(ep_);
    return std::move(res_);
  }

 private:
  std::int64_t gap() {
    if (cfg_.arrival == EngineConfig::Arrival::Constant) return static_cast<std::int64_t>(1e9 / rate_);
    return static_cast<std::int64_t>(std::exponential_distribution<double>(rate_)(rng_) * 1e9);
  }
  bool is_measured(std::int64_t t) const { return t >= measure_start_ns_ && t < end_ns_; }

  void schedule_until(std::int64_t now) {
    if (cfg_.mode != EngineConfig::Mode::Open) return;
    while (next_ns_ <= now && next_ns_ < end_ns_) {
      if (is_measured(next_ns_)) ++res_.scheduled;
      if (backlog_.size() >= cfg_.max_backlog) {
        if (is_measured(next_ns_)) ++res_.backlog_dropped;
      } else {
        backlog_.push_back({wl_.next(), next_ns_});
      }
      next_ns_ += gap();
    }
  }

  void dispatch(std::int64_t now) {
    if (cfg_.mode == EngineConfig::Mode::Open) {
      while (!backlog_.empty() && !idle_.empty()) {
        const std::size_t i = idle_.back();
        idle_.pop_back();
        Pending p = std::move(backlog_.front());
        backlog_.pop_front();
        send(i, std::move(p.req), p.scheduled_ns);
      }
    } else if (now < end_ns_) {
      for (std::size_t k = 0; k < idle_.size();) {
        const std::size_t i = idle_[k];
        if (conns_[i].ready_at_ns <= now) {
          idle_[k] = idle_.back();
          idle_.pop_back();
          const std::int64_t t = now_ns();
          if (is_measured(t)) ++res_.scheduled;
          send(i, wl_.next(), t);  // closed loop: "scheduled" = the moment it is issued
        } else {
          ++k;
        }
      }
    }
  }

  void send(std::size_t i, Request req, std::int64_t scheduled_ns) {
    Conn& c = conns_[i];
    c.busy = true;
    c.op = req.op;
    c.scheduled_ns = scheduled_ns;
    c.measured = is_measured(scheduled_ns);
    c.out = std::move(req.wire);
    c.out_off = 0;
    c.sent_ns = now_ns();
    flush(i);
  }

  void flush(std::size_t i) {
    Conn& c = conns_[i];
    while (c.out_off < c.out.size()) {
      const auto n = ::send(c.fd, c.out.data() + c.out_off, c.out.size() - c.out_off, MSG_NOSIGNAL);
      if (n > 0) {
        c.out_off += static_cast<std::size_t>(n);
      } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        set_write_interest(i, true);
        return;
      } else {
        fail(i);
        return;
      }
    }
    if (c.want_write) set_write_interest(i, false);
  }

  void handle(std::size_t i, std::uint32_t ev) {
    if (i >= conns_.size() || conns_[i].fd < 0) return;
    if (ev & EPOLLOUT) flush(i);
    if (ev & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
      char buf[65536];
      for (;;) {
        const auto n = ::recv(conns_[i].fd, buf, sizeof buf, 0);
        if (n > 0) {
          auto st = conns_[i].parser.feed(std::string_view(buf, static_cast<std::size_t>(n)));
          while (st == ResponseParser::State::Complete) {
            complete(i, conns_[i].parser.take());
            if (conns_[i].fd < 0) return;  // reconnected / closed inside complete()
            st = conns_[i].parser.poll();
          }
          if (st == ResponseParser::State::Error) {
            if (conns_[i].measured) ++res_.parse_errors;
            reconnect(i);
            return;
          }
        } else if (n == 0) {  // server closed the connection
          fail(i);
          return;
        } else {
          if (errno == EAGAIN || errno == EWOULDBLOCK) return;
          fail(i);
          return;
        }
      }
    }
  }

  void complete(std::size_t i, HttpResponse r) {
    Conn& c = conns_[i];
    if (!c.busy) {  // unsolicited response: protocol error
      ++res_.parse_errors;
      reconnect(i);
      return;
    }
    const std::int64_t done = now_ns();
    if (c.measured) {
      ++res_.completed;
      OpStats& s = res_.ops[static_cast<int>(c.op)];
      s.response.record(static_cast<std::uint64_t>(done - c.scheduled_ns));
      s.service.record(static_cast<std::uint64_t>(done - c.sent_ns));
      const bool is_error = r.status >= 400;
      if (r.status >= 500) ++s.http_5xx;
      else if (r.status >= 400) ++s.http_4xx;
      else ++s.ok;
      if (c.op == Op::Route && r.body.find("\"cache\":\"route_hit\"") != std::string::npos) ++res_.route_cache_hits;
      const auto sec = static_cast<std::size_t>(std::max<std::int64_t>(0, done - measure_start_ns_) / 1'000'000'000);
      if (sec < res_.timeline.size()) {
        if (!res_.timeline[sec]) res_.timeline[sec] = std::make_unique<SecondStats>();
        auto& ss = *res_.timeline[sec];
        ++ss.completed;
        if (is_error) ++ss.errors;
        ss.response.record(static_cast<std::uint64_t>(done - c.scheduled_ns));
      }
    }
    c.busy = false;
    c.ready_at_ns = done + static_cast<std::int64_t>(cfg_.think_ms * 1e6);
    if (!r.keep_alive) {
      reconnect(i);
      return;
    }
    idle_.push_back(i);
  }

  void fail(std::size_t i) {
    if (conns_[i].busy && conns_[i].measured) ++res_.conn_errors;
    reconnect(i);
  }

  // Drop the connection (and its in-flight request, already counted by the caller) and open a new one.
  void reconnect(std::size_t i) {
    Conn& c = conns_[i];
    const bool was_idle = !c.busy && std::find(idle_.begin(), idle_.end(), i) != idle_.end();
    if (was_idle) idle_.erase(std::find(idle_.begin(), idle_.end(), i));
    if (c.fd >= 0) ::close(c.fd);  // closing removes it from the epoll set
    c = Conn{};
    ++res_.reconnects;
    if (open_conn(i)) {
      idle_.push_back(i);
    } else {
      ++dead_;
      ++res_.conn_errors;
    }
  }

  bool open_conn(std::size_t i) {
    const int fd = connect_to(cfg_.host, cfg_.port);
    if (fd < 0) return false;
    conns_[i].fd = fd;
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = i;
    ::epoll_ctl(ep_, EPOLL_CTL_ADD, fd, &ev);
    return true;
  }

  void set_write_interest(std::size_t i, bool on) {
    Conn& c = conns_[i];
    epoll_event ev{};
    ev.events = EPOLLIN | (on ? EPOLLOUT : 0u);
    ev.data.u64 = i;
    ::epoll_ctl(ep_, EPOLL_CTL_MOD, c.fd, &ev);
    c.want_write = on;
  }

  const EngineConfig& cfg_;
  unsigned idx_;
  Workload wl_;
  std::mt19937_64 rng_;
  std::int64_t start_ns_ = 0, measure_start_ns_ = 0, end_ns_ = 0, next_ns_ = 0, timeout_ns_ = 0;
  double rate_ = 0;
  int ep_ = -1;
  std::vector<Conn> conns_;
  std::vector<std::size_t> idle_;
  std::size_t dead_ = 0;
  std::deque<Pending> backlog_;
  EngineResult res_;
};

}  // namespace

void EngineResult::merge(EngineResult&& o) {
  scheduled += o.scheduled;
  completed += o.completed;
  conn_errors += o.conn_errors;
  parse_errors += o.parse_errors;
  timeouts += o.timeouts;
  backlog_dropped += o.backlog_dropped;
  unfinished += o.unfinished;
  route_cache_hits += o.route_cache_hits;
  reconnects += o.reconnects;
  for (int k = 0; k < kOps; ++k) {
    ops[k].response.merge(o.ops[k].response);
    ops[k].service.merge(o.ops[k].service);
    ops[k].ok += o.ops[k].ok;
    ops[k].http_4xx += o.ops[k].http_4xx;
    ops[k].http_5xx += o.ops[k].http_5xx;
  }
  if (timeline.size() < o.timeline.size()) timeline.resize(o.timeline.size());
  for (std::size_t s = 0; s < o.timeline.size(); ++s) {
    if (!o.timeline[s]) continue;
    if (!timeline[s]) {
      timeline[s] = std::move(o.timeline[s]);
    } else {
      timeline[s]->completed += o.timeline[s]->completed;
      timeline[s]->errors += o.timeline[s]->errors;
      timeline[s]->response.merge(o.timeline[s]->response);
    }
  }
}

EngineResult run_engine(const EngineConfig& cfg) {
  if (cfg.threads == 0 || cfg.conns_per_thread == 0) throw std::invalid_argument("threads and connections must be > 0");
  if (cfg.mode == EngineConfig::Mode::Open && cfg.rate <= 0) throw std::invalid_argument("open loop needs rate > 0");
  // All threads share one start instant so their schedules line up; connections are opened before it.
  const std::int64_t start = now_ns() + 300'000'000;
  std::vector<std::unique_ptr<Worker>> workers;
  for (unsigned t = 0; t < cfg.threads; ++t) {
    workers.push_back(std::make_unique<Worker>(cfg, t, start));
    workers.back()->connect_all();
  }
  std::vector<EngineResult> results(cfg.threads);
  std::vector<std::thread> ts;
  for (unsigned t = 0; t < cfg.threads; ++t) {
    ts.emplace_back([&, t] {
      while (now_ns() < start) std::this_thread::sleep_for(std::chrono::microseconds(200));
      results[t] = workers[t]->run();
    });
  }
  for (auto& t : ts) t.join();
  EngineResult total;
  total.duration_s = cfg.duration_s;
  total.timeline.resize(static_cast<std::size_t>(cfg.duration_s) + 1);
  for (auto& r : results) total.merge(std::move(r));
  return total;
}

}  // namespace graphion::loadgen
