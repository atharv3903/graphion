#pragma once
// DbPool: BlockingPool specialised for MySQL connections.
//   * Factory opens a Connection with the configured parameters.
//   * A connection that observed a "connection lost" error is not returned to the pool;
//     its slot is freed so the next acquire opens a fresh connection (self-healing after a DB restart).

#include <chrono>
#include <optional>

#include "store/mysql.h"
#include "util/blocking_pool.h"

namespace graphion {

class DbPool {
 public:
  using Lease = BlockingPool<mysql::Connection>::Lease;

  DbPool(mysql::ConnParams params, std::size_t capacity);

  std::optional<Lease> acquire(std::chrono::milliseconds timeout) { return pool_.acquire(timeout); }
  PoolStats stats() const { return pool_.stats(); }
  const mysql::ConnParams& params() const noexcept { return params_; }

  // Opens `n` connections up front so the first requests do not pay connection setup.
  void prewarm(std::size_t n);

 private:
  mysql::ConnParams params_;
  BlockingPool<mysql::Connection> pool_;
};

}  // namespace graphion
