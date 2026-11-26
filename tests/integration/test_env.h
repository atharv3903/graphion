#pragma once
// Integration tests need a running MySQL (scripts/db_up.sh) and GRAPHION_DB_* in the environment
// (scripts/env.sh). Without GRAPHION_DB_PASSWORD set, every integration test is skipped, not failed.

#include <gtest/gtest.h>

#include <cstdlib>

#include "config/config.h"
#include "store/mysql.h"

namespace graphion::testenv {

inline bool db_configured() {
  const char* p = std::getenv("GRAPHION_DB_PASSWORD");
  return p && *p;
}

inline mysql::ConnParams params() {
  ServerConfig cfg;
  cfg.db.user = "graphion";
  cfg.db.database = "graphion";
  cfg.db.port = 3307;
  apply_env(cfg);
  return cfg.db;
}

}  // namespace graphion::testenv

#define REQUIRE_DB()                                                                  \
  do {                                                                                \
    if (!graphion::testenv::db_configured())                                          \
      GTEST_SKIP() << "GRAPHION_DB_PASSWORD not set; run scripts/db_up.sh and source scripts/env.sh"; \
  } while (0)
