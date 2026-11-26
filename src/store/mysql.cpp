#include "store/mysql.h"

#include <errmsg.h>  // CR_* client error codes
#include <mysql.h>

#include <cstring>
#include <mutex>
#include <utility>

namespace graphion::mysql {

// ------------------------------------------------------------------ library / thread init

namespace {
std::once_flag g_lib_once;

struct ThreadInit {
  ThreadInit() { mysql_thread_init(); }
  ~ThreadInit() { mysql_thread_end(); }  // runs at thread exit: frees per-thread client state
};
}  // namespace

void library_init() {
  std::call_once(g_lib_once, [] {
    if (mysql_library_init(0, nullptr, nullptr) != 0) {
      throw Error("mysql_library_init", 0, "failed to initialise libmysqlclient");
    }
  });
}

void ensure_thread_init() {
  library_init();
  thread_local ThreadInit t;
  (void)t;
}

void library_end() { mysql_library_end(); }

// ------------------------------------------------------------------ Error

Error::Error(const std::string& context, unsigned code, const std::string& message)
    : std::runtime_error(context + ": [" + std::to_string(code) + "] " + message), code_(code) {}

bool Error::connection_lost() const noexcept {
  switch (code_) {
    case CR_SERVER_GONE_ERROR:   // 2006: server has gone away
    case CR_SERVER_LOST:         // 2013: lost connection during query (also read timeout)
    case CR_CONN_HOST_ERROR:     // 2003: cannot connect
    case CR_CONNECTION_ERROR:    // 2002
    case 4031:                   // ER_CLIENT_INTERACTION_TIMEOUT: server closed an idle connection
      return true;
    default:
      return false;
  }
}

// ------------------------------------------------------------------ Result

Result::Result(MYSQL_RES* r) : res_(r), ncols_(r ? mysql_num_fields(r) : 0) {}

Result::Result(Result&& o) noexcept
    : res_(std::exchange(o.res_, nullptr)),
      ncols_(std::exchange(o.ncols_, 0)),
      row_(std::exchange(o.row_, nullptr)),
      lengths_(std::exchange(o.lengths_, nullptr)) {}

Result& Result::operator=(Result&& o) noexcept {
  if (this != &o) {
    if (res_) mysql_free_result(res_);
    res_ = std::exchange(o.res_, nullptr);
    ncols_ = std::exchange(o.ncols_, 0);
    row_ = std::exchange(o.row_, nullptr);
    lengths_ = std::exchange(o.lengths_, nullptr);
  }
  return *this;
}

Result::~Result() {
  if (res_) mysql_free_result(res_);
}

bool Result::next() {
  if (!res_) return false;
  row_ = mysql_fetch_row(res_);
  if (!row_) return false;
  lengths_ = mysql_fetch_lengths(res_);
  return true;
}

std::optional<std::string_view> Result::get(unsigned col) const {
  if (!row_ || col >= ncols_ || row_[col] == nullptr) return std::nullopt;
  return std::string_view(row_[col], lengths_[col]);
}

std::uint64_t Result::rows() const noexcept { return res_ ? mysql_num_rows(res_) : 0; }

// ------------------------------------------------------------------ Connection

Connection::Connection(const ConnParams& p) {
  ensure_thread_init();
  h_ = mysql_init(nullptr);
  if (!h_) throw Error("mysql_init", 0, "out of memory");

  unsigned ct = p.connect_timeout_s, rt = p.read_timeout_s, wt = p.write_timeout_s;
  mysql_options(h_, MYSQL_OPT_CONNECT_TIMEOUT, &ct);
  mysql_options(h_, MYSQL_OPT_READ_TIMEOUT, &rt);
  mysql_options(h_, MYSQL_OPT_WRITE_TIMEOUT, &wt);
  mysql_options(h_, MYSQL_SET_CHARSET_NAME, "utf8mb4");
  unsigned proto = MYSQL_PROTOCOL_TCP;
  mysql_options(h_, MYSQL_OPT_PROTOCOL, &proto);
  if (p.local_infile) {
    unsigned on = 1;
    mysql_options(h_, MYSQL_OPT_LOCAL_INFILE, &on);
  }
  if (!p.tls) {
    unsigned ssl_mode = SSL_MODE_DISABLED;
    mysql_options(h_, MYSQL_OPT_SSL_MODE, &ssl_mode);
    // MySQL 8's default auth plugin (caching_sha2_password) must never send the password in clear.
    // Without TLS, the first (full) authentication encrypts it with the server's RSA public key;
    // this option lets the client request that key. Without it, connect fails with error 2061.
    bool get_key = true;
    mysql_options(h_, MYSQL_OPT_GET_SERVER_PUBLIC_KEY, &get_key);
  }

  if (!mysql_real_connect(h_, p.host.c_str(), p.user.c_str(), p.password.c_str(),
                          p.database.empty() ? nullptr : p.database.c_str(), p.port, nullptr, 0)) {
    Error e("connect " + p.host + ":" + std::to_string(p.port), mysql_errno(h_), mysql_error(h_));
    mysql_close(h_);
    h_ = nullptr;
    throw e;
  }
}

Connection::~Connection() {
  if (h_) {
    ensure_thread_init();
    statements_.clear();  // statements must be closed while the connection still exists
    mysql_close(h_);
  }
}

Statement& Connection::prepared(const std::string& sql) {
  auto it = statements_.find(sql);
  if (it == statements_.end()) it = statements_.emplace(sql, std::make_unique<Statement>(*this, sql)).first;
  return *it->second;
}

void Connection::fail(const char* context) {
  Error e(context, mysql_errno(h_), mysql_error(h_));
  if (e.connection_lost()) broken_ = true;
  throw e;
}

void Connection::ping() {
  ensure_thread_init();
  if (mysql_ping(h_) != 0) fail("ping");
}

std::uint64_t Connection::execute(std::string_view sql) {
  ensure_thread_init();
  if (mysql_real_query(h_, sql.data(), sql.size()) != 0) fail("execute");
  // If the statement unexpectedly returned rows, drain them so the connection stays usable.
  if (mysql_field_count(h_) > 0) {
    MYSQL_RES* r = mysql_store_result(h_);
    if (r) mysql_free_result(r);
  }
  return mysql_affected_rows(h_);
}

Result Connection::query(std::string_view sql) {
  ensure_thread_init();
  if (mysql_real_query(h_, sql.data(), sql.size()) != 0) fail("query");
  MYSQL_RES* r = mysql_store_result(h_);
  if (!r) {
    if (mysql_field_count(h_) == 0) return Result();  // statement had no result set
    fail("store_result");
  }
  return Result(r);
}

std::unique_ptr<Statement> Connection::prepare(std::string_view sql) {
  return std::make_unique<Statement>(*this, sql);
}

unsigned long Connection::server_thread_id() {
  ensure_thread_init();
  return mysql_thread_id(h_);
}

// ------------------------------------------------------------------ Statement

struct Statement::Column {
  enum class Kind { Int, Double, Str } kind = Kind::Str;
  bool is_unsigned = false;
  std::int64_t i = 0;
  double d = 0;
  std::vector<char> s;
  unsigned long length = 0;
  bool is_null = false;
  bool error = false;  // set by the client library when the buffer was too small
};

Statement::Statement(Connection& conn, std::string_view sql) : conn_(conn) {
  ensure_thread_init();
  stmt_ = mysql_stmt_init(conn_.h_);
  if (!stmt_) conn_.fail("stmt_init");
  if (mysql_stmt_prepare(stmt_, sql.data(), sql.size()) != 0) fail("stmt_prepare");
  param_count_ = mysql_stmt_param_count(stmt_);
  param_binds_ = std::make_unique<MYSQL_BIND[]>(param_count_ ? param_count_ : 1);
}

Statement::~Statement() {
  if (stmt_) {
    ensure_thread_init();
    free_result();
    mysql_stmt_close(stmt_);
  }
}

void Statement::fail(const char* context) {
  Error e(context, mysql_stmt_errno(stmt_), mysql_stmt_error(stmt_));
  if (e.connection_lost()) conn_.broken_ = true;
  throw e;
}

void Statement::free_result() noexcept {
  if (has_result_) {
    mysql_stmt_free_result(stmt_);
    has_result_ = false;
  }
}

void Statement::execute(std::span<const Value> params) {
  ensure_thread_init();
  if (params.size() != param_count_) {
    throw Error("stmt_execute", 0,
                "expected " + std::to_string(param_count_) + " params, got " + std::to_string(params.size()));
  }
  free_result();
  affected_ = 0;

  // Copy values so the buffers we point MYSQL_BIND at stay alive and fixed until execute returns.
  param_values_.assign(params.begin(), params.end());
  param_lengths_.assign(param_count_, 0);
  std::memset(param_binds_.get(), 0, sizeof(MYSQL_BIND) * (param_count_ ? param_count_ : 1));

  for (unsigned i = 0; i < param_count_; ++i) {
    MYSQL_BIND& b = param_binds_[i];
    Value& v = param_values_[i];
    if (std::holds_alternative<std::monostate>(v)) {
      b.buffer_type = MYSQL_TYPE_NULL;
    } else if (auto* pi = std::get_if<std::int64_t>(&v)) {
      b.buffer_type = MYSQL_TYPE_LONGLONG;
      b.buffer = pi;
      b.is_unsigned = false;
    } else if (auto* pu = std::get_if<std::uint64_t>(&v)) {
      b.buffer_type = MYSQL_TYPE_LONGLONG;
      b.buffer = pu;
      b.is_unsigned = true;
    } else if (auto* pd = std::get_if<double>(&v)) {
      b.buffer_type = MYSQL_TYPE_DOUBLE;
      b.buffer = pd;
    } else {
      auto& str = std::get<std::string>(v);
      b.buffer_type = MYSQL_TYPE_STRING;
      b.buffer = str.data();
      b.buffer_length = str.size();
      param_lengths_[i] = str.size();
      b.length = &param_lengths_[i];
    }
  }
  if (param_count_ > 0 && mysql_stmt_bind_param(stmt_, param_binds_.get()) != 0) fail("stmt_bind_param");
  if (mysql_stmt_execute(stmt_) != 0) fail("stmt_execute");

  MYSQL_RES* meta = mysql_stmt_result_metadata(stmt_);
  if (!meta) {
    affected_ = mysql_stmt_affected_rows(stmt_);
    return;
  }
  // Result set: describe columns from metadata, bind typed buffers, buffer all rows client-side.
  const unsigned ncols = mysql_num_fields(meta);
  MYSQL_FIELD* fields = mysql_fetch_fields(meta);
  columns_.assign(ncols, Column{});
  for (unsigned c = 0; c < ncols; ++c) {
    Column& col = columns_[c];
    switch (fields[c].type) {
      case MYSQL_TYPE_TINY:
      case MYSQL_TYPE_SHORT:
      case MYSQL_TYPE_LONG:
      case MYSQL_TYPE_INT24:
      case MYSQL_TYPE_LONGLONG:
      case MYSQL_TYPE_YEAR:
        col.kind = Column::Kind::Int;
        col.is_unsigned = (fields[c].flags & UNSIGNED_FLAG) != 0;
        break;
      case MYSQL_TYPE_FLOAT:
      case MYSQL_TYPE_DOUBLE:
        col.kind = Column::Kind::Double;
        break;
      default:  // strings, decimals, dates, blobs: fetched as text/bytes
        col.kind = Column::Kind::Str;
        col.s.resize(256);  // grown on demand if a value is longer (see fetch)
        break;
    }
  }
  mysql_free_result(meta);
  bind_results();
  if (mysql_stmt_store_result(stmt_) != 0) fail("stmt_store_result");
  has_result_ = true;
}

void Statement::bind_results() {
  const auto ncols = columns_.size();
  result_binds_ = std::make_unique<MYSQL_BIND[]>(ncols ? ncols : 1);
  std::memset(result_binds_.get(), 0, sizeof(MYSQL_BIND) * (ncols ? ncols : 1));
  for (std::size_t c = 0; c < ncols; ++c) {
    Column& col = columns_[c];
    MYSQL_BIND& b = result_binds_[c];
    switch (col.kind) {
      case Column::Kind::Int:
        b.buffer_type = MYSQL_TYPE_LONGLONG;
        b.buffer = &col.i;
        b.is_unsigned = col.is_unsigned;
        break;
      case Column::Kind::Double:
        b.buffer_type = MYSQL_TYPE_DOUBLE;
        b.buffer = &col.d;
        break;
      case Column::Kind::Str:
        b.buffer_type = MYSQL_TYPE_STRING;
        b.buffer = col.s.data();
        b.buffer_length = col.s.size();
        break;
    }
    b.length = &col.length;
    b.is_null = &col.is_null;
    b.error = &col.error;
  }
  if (ncols > 0 && mysql_stmt_bind_result(stmt_, result_binds_.get()) != 0) fail("stmt_bind_result");
}

bool Statement::fetch(std::vector<Value>& row) {
  ensure_thread_init();
  if (!has_result_) return false;
  const int rc = mysql_stmt_fetch(stmt_);
  if (rc == MYSQL_NO_DATA) return false;
  if (rc == 1) fail("stmt_fetch");
  // rc == 0 (ok) or MYSQL_DATA_TRUNCATED (some string buffer was too small).

  bool rebind = false;
  row.resize(columns_.size());
  for (unsigned c = 0; c < columns_.size(); ++c) {
    Column& col = columns_[c];
    if (col.is_null) {
      row[c] = std::monostate{};
      continue;
    }
    switch (col.kind) {
      case Column::Kind::Int:
        if (col.is_unsigned) {
          row[c] = static_cast<std::uint64_t>(col.i);
        } else {
          row[c] = col.i;
        }
        break;
      case Column::Kind::Double:
        row[c] = col.d;
        break;
      case Column::Kind::Str:
        if (col.length > col.s.size()) {
          // Truncated: grow the buffer and re-read just this column from the buffered row.
          col.s.resize(col.length);
          MYSQL_BIND b;
          std::memset(&b, 0, sizeof b);
          b.buffer_type = MYSQL_TYPE_STRING;
          b.buffer = col.s.data();
          b.buffer_length = col.s.size();
          unsigned long len = 0;
          b.length = &len;
          if (mysql_stmt_fetch_column(stmt_, &b, c, 0) != 0) fail("stmt_fetch_column");
          rebind = true;  // the bound buffer moved; future fetches must use the new address
        }
        row[c] = std::string(col.s.data(), col.length);
        break;
    }
  }
  if (rebind) bind_results();
  return true;
}

}  // namespace graphion::mysql
