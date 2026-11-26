#include "loadgen/http.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <stdexcept>

namespace graphion::loadgen {

namespace {
bool iequals(std::string_view a, std::string_view b) {
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); });
}
std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}
}  // namespace

ResponseParser::State ResponseParser::feed(std::string_view bytes) {
  buf_.append(bytes.data(), bytes.size());
  return parse();
}

ResponseParser::State ResponseParser::poll() { return parse(); }

ResponseParser::State ResponseParser::parse() {
  if (ready_) return State::Complete;
  if (!error_.empty()) return State::Error;
  const auto hdr_end = buf_.find("\r\n\r\n");
  if (hdr_end == std::string::npos) {
    if (buf_.size() > 64 * 1024) {
      error_ = "header section larger than 64 KB";
      return State::Error;
    }
    return State::NeedMore;
  }
  const std::string_view head(buf_.data(), hdr_end);
  // Status line: HTTP/1.1 200 OK
  const auto line_end = head.find("\r\n");
  const std::string_view status_line = head.substr(0, line_end);
  if (status_line.rfind("HTTP/1.", 0) != 0 || status_line.size() < 12) {
    error_ = "bad status line";
    return State::Error;
  }
  HttpResponse r;
  if (std::from_chars(status_line.data() + 9, status_line.data() + 12, r.status).ec != std::errc()) {
    error_ = "bad status code";
    return State::Error;
  }
  std::optional<std::size_t> content_length;
  std::size_t pos = (line_end == std::string_view::npos) ? head.size() : line_end + 2;
  while (pos < head.size()) {
    auto next = head.find("\r\n", pos);
    if (next == std::string_view::npos) next = head.size();
    const std::string_view line = head.substr(pos, next - pos);
    pos = next + 2;
    const auto colon = line.find(':');
    if (colon == std::string_view::npos) continue;
    const auto name = trim(line.substr(0, colon));
    const auto value = trim(line.substr(colon + 1));
    if (iequals(name, "content-length")) {
      std::size_t n = 0;
      if (std::from_chars(value.data(), value.data() + value.size(), n).ec != std::errc()) {
        error_ = "bad Content-Length";
        return State::Error;
      }
      content_length = n;
    } else if (iequals(name, "transfer-encoding") && !iequals(value, "identity")) {
      error_ = "unsupported Transfer-Encoding";
      return State::Error;
    } else if (iequals(name, "connection") && iequals(value, "close")) {
      r.keep_alive = false;
    }
  }
  const bool no_body = r.status == 204 || r.status == 304 || (r.status >= 100 && r.status < 200);
  if (!content_length && !no_body) {
    error_ = "response without Content-Length";
    return State::Error;
  }
  const std::size_t body_len = content_length.value_or(0);
  const std::size_t total = hdr_end + 4 + body_len;
  if (buf_.size() < total) return State::NeedMore;
  r.body.assign(buf_, hdr_end + 4, body_len);
  ready_ = std::move(r);
  consumed_ = total;
  return State::Complete;
}

HttpResponse ResponseParser::take() {
  HttpResponse r = std::move(*ready_);
  ready_.reset();
  buf_.erase(0, consumed_);
  consumed_ = 0;
  return r;
}

void ResponseParser::reset() {
  buf_.clear();
  ready_.reset();
  consumed_ = 0;
  error_.clear();
}

std::string build_get(std::string_view host, std::string_view path) {
  std::string s;
  s.reserve(path.size() + host.size() + 64);
  s += "GET ";
  s += path;
  s += " HTTP/1.1\r\nHost: ";
  s += host;
  s += "\r\nConnection: keep-alive\r\n\r\n";
  return s;
}

std::string build_post_json(std::string_view host, std::string_view path, std::string_view json) {
  std::string s;
  s += "POST ";
  s += path;
  s += " HTTP/1.1\r\nHost: ";
  s += host;
  s += "\r\nConnection: keep-alive\r\nContent-Type: application/json\r\nContent-Length: ";
  s += std::to_string(json.size());
  s += "\r\n\r\n";
  s += json;
  return s;
}

HttpResponse blocking_get(const std::string& host, std::uint16_t port, const std::string& path, int timeout_ms) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) throw std::runtime_error("socket() failed");
  struct Closer {
    int fd;
    ~Closer() { ::close(fd); }
  } closer{fd};
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) throw std::runtime_error("bad IPv4 address: " + host);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0)
    throw std::runtime_error("connect " + host + ":" + std::to_string(port) + ": " + std::strerror(errno));
  const std::string req = build_get(host, path);
  for (std::size_t off = 0; off < req.size();) {
    const auto n = ::send(fd, req.data() + off, req.size() - off, MSG_NOSIGNAL);
    if (n <= 0) throw std::runtime_error("send failed");
    off += static_cast<std::size_t>(n);
  }
  ResponseParser parser;
  char buf[16384];
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  for (;;) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    if (left <= 0) throw std::runtime_error("timeout reading " + path);
    pollfd p{fd, POLLIN, 0};
    if (::poll(&p, 1, static_cast<int>(left)) <= 0) continue;
    const auto n = ::recv(fd, buf, sizeof buf, 0);
    if (n <= 0) throw std::runtime_error("connection closed while reading " + path);
    const auto st = parser.feed(std::string_view(buf, static_cast<std::size_t>(n)));
    if (st == ResponseParser::State::Complete) return parser.take();
    if (st == ResponseParser::State::Error) throw std::runtime_error("bad response: " + parser.error());
  }
}

}  // namespace graphion::loadgen
