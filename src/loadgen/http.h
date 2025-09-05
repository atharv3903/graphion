#pragma once
// Minimal HTTP/1.1 client pieces for the load generator.
//
// The parser is incremental: bytes arrive in arbitrary fragments from a non-blocking socket, and
// feed() is called with whatever was read. It handles exactly what our server sends: a status line,
// headers, and a Content-Length body. Anything else (chunked encoding, missing length on a response
// that should have a body, garbage) is reported as an error rather than guessed at.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace graphion::loadgen {

struct HttpResponse {
  int status = 0;
  bool keep_alive = true;  // false if the server sent "Connection: close"
  std::string body;
};

class ResponseParser {
 public:
  enum class State { NeedMore, Complete, Error };

  // Appends bytes; returns Complete once a full response is buffered (take it with take()).
  State feed(std::string_view bytes);
  // Re-examines buffered bytes (after take(), a second pipelined response may already be complete).
  State poll();
  HttpResponse take();  // only valid after Complete; keeps any bytes that follow the response
  const std::string& error() const noexcept { return error_; }
  void reset();

 private:
  State parse();
  std::string buf_;
  std::optional<HttpResponse> ready_;
  std::size_t consumed_ = 0;
  std::string error_;
};

// "GET <path> HTTP/1.1" with Host and keep-alive.
std::string build_get(std::string_view host, std::string_view path);
// "POST <path> HTTP/1.1" with a JSON body.
std::string build_post_json(std::string_view host, std::string_view path, std::string_view json);

// Blocking one-shot GET on a fresh connection (used to scrape /metrics and read /v1/graph).
// Throws std::runtime_error on connection or protocol failure.
HttpResponse blocking_get(const std::string& host, std::uint16_t port, const std::string& path, int timeout_ms = 5000);

}  // namespace graphion::loadgen
