#pragma once
// Thin RAII layer over the MySQL C API (libmysqlclient).
//
// Why the C API and not a C++ connector or an async client:
//   * Full control over blocking behaviour, timeouts and prepared statements.
//   * Search workers (stage 3+) are ordinary threads that block on the DB; the C API fits that model.
//
// Thread-safety contract (from the MySQL docs, enforced by our pool):
//   * A Connection (and its Statements) must be used by ONE thread at a time.
//   * Every thread that calls into libmysqlclient must have called mysql_thread_init();
//     we do that lazily per thread via ensure_thread_init().

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

// Forward declarations of the C API types, so users of this header do not pull in <mysql.h>.
struct MYSQL;
struct MYSQL_RES;
struct MYSQL_STMT;
struct MYSQL_BIND;

namespace graphion::mysql {

struct ConnParams {
  std::string host = "127.0.0.1";
  unsigned port = 3306;
  std::string user;
  std::string password;
  std::string database;
  unsigned connect_timeout_s = 3;
  unsigned read_timeout_s = 5;   // per network read; bounds how long a dead server can block a thread
  unsigned write_timeout_s = 5;
  bool tls = false;              // dev setup: plaintext over loopback; see docs/CONCEPTS.md (auth gotcha)
  // Allow LOAD DATA LOCAL INFILE (client reads the file and streams it). Off by default: a
  // malicious server could ask a client with this enabled to send arbitrary local files, so only
  // the offline loader tool turns it on.
  bool local_infile = false;
};

class Error : public std::runtime_error {
 public:
  Error(const std::string& context, unsigned code, const std::string& message);
  unsigned code() const noexcept { return code_; }
  // True for errors meaning the connection is unusable (server gone, lost, killed, timed out).
  bool connection_lost() const noexcept;

 private:
  unsigned code_;
};

// Process-wide init (idempotent, thread-safe). Must be called before any threads use the API.
void library_init();
// Per-thread init; cheap after the first call on a thread. Called internally by every method.
void ensure_thread_init();
// Process-wide teardown; call once at exit after all connections are closed.
void library_end();

// Row value for prepared statements.
using Value = std::variant<std::monostate, std::int64_t, std::uint64_t, double, std::string>;

// Result of a text-protocol query, fully buffered client-side (mysql_store_result).
class Result {
 public:
  Result() = default;
  explicit Result(MYSQL_RES* r);
  Result(Result&& o) noexcept;
  Result& operator=(Result&& o) noexcept;
  Result(const Result&) = delete;
  Result& operator=(const Result&) = delete;
  ~Result();

  bool next();                                          // advance to next row
  std::optional<std::string_view> get(unsigned col) const;  // nullopt = SQL NULL
  unsigned columns() const noexcept { return ncols_; }
  std::uint64_t rows() const noexcept;
  bool empty() const noexcept { return res_ == nullptr; }

 private:
  MYSQL_RES* res_ = nullptr;
  unsigned ncols_ = 0;
  char** row_ = nullptr;
  unsigned long* lengths_ = nullptr;
};

class Statement;

class Connection {
 public:
  explicit Connection(const ConnParams& params);
  ~Connection();
  // Not movable: Statements hold a reference, and MYSQL* identity matters to the C API.
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  void ping();                                   // throws Error on failure
  std::uint64_t execute(std::string_view sql);   // statement without result; returns affected rows
  Result query(std::string_view sql);            // text protocol, buffered result
  std::unique_ptr<Statement> prepare(std::string_view sql);
  // Prepared once per connection and reused: the hot adjacency query is parsed once per pooled
  // connection instead of once per request. Owned by the connection (closed before it).
  Statement& prepared(const std::string& sql);

  bool broken() const noexcept { return broken_; }  // a connection-lost error was observed
  unsigned long server_thread_id();               // MySQL connection id (used by tests to KILL it)

 private:
  friend class Statement;
  [[noreturn]] void fail(const char* context);
  MYSQL* h_ = nullptr;
  bool broken_ = false;
  std::unordered_map<std::string, std::unique_ptr<Statement>> statements_;
};

// Server-side prepared statement. Parameters and results are bound with typed buffers,
// so values never pass through SQL text (no injection, no string parsing of numbers).
class Statement {
 public:
  Statement(Connection& conn, std::string_view sql);
  ~Statement();
  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;

  unsigned param_count() const noexcept { return param_count_; }

  // Executes with the given parameters. If the statement produces rows they are buffered
  // client-side and read with fetch(); otherwise affected_rows() reports the DML count.
  void execute(std::span<const Value> params = {});
  bool fetch(std::vector<Value>& row);  // false when no more rows
  std::uint64_t affected_rows() const noexcept { return affected_; }

 private:
  struct Column;
  [[noreturn]] void fail(const char* context);
  void free_result() noexcept;
  void bind_results();

  Connection& conn_;
  MYSQL_STMT* stmt_ = nullptr;
  unsigned param_count_ = 0;
  std::vector<Value> param_values_;          // owns parameter buffers during execute
  std::vector<unsigned long> param_lengths_;
  std::unique_ptr<MYSQL_BIND[]> param_binds_;
  std::vector<Column> columns_;
  std::unique_ptr<MYSQL_BIND[]> result_binds_;
  bool has_result_ = false;
  std::uint64_t affected_ = 0;
};

}  // namespace graphion::mysql
