#include "store/db_pool.h"

#include <vector>

namespace graphion {

DbPool::DbPool(mysql::ConnParams params, std::size_t capacity)
    : params_(std::move(params)),
      pool_(
          capacity,
          [this] { return std::make_unique<mysql::Connection>(params_); },
          [](const mysql::Connection& c) { return !c.broken(); }) {}

void DbPool::prewarm(std::size_t n) {
  std::vector<Lease> held;  // hold them simultaneously so the pool must create n distinct connections
  for (std::size_t i = 0; i < n && i < pool_.capacity(); ++i) {
    auto lease = pool_.acquire(std::chrono::seconds(10));
    if (!lease) break;
    held.push_back(std::move(*lease));
  }
}  // leases released here -> n idle connections

}  // namespace graphion
