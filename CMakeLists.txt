cmake_minimum_required(VERSION 3.25)
project(graphion VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(GRAPHION_WERROR "Treat warnings as errors" ON)
set(GRAPHION_SANITIZER "" CACHE STRING "Sanitizer list passed to -fsanitize= (empty = none)")

# ---- warnings and sanitizers (apply to our code only; dependencies come from vcpkg) ----
add_compile_options(-Wall -Wextra -Wshadow -Wnon-virtual-dtor -Wold-style-cast -Wcast-align
                    -Wunused -Woverloaded-virtual -Wnull-dereference -Wdouble-promotion)
if(GRAPHION_WERROR)
  add_compile_options(-Werror)
endif()
if(GRAPHION_SANITIZER)
  add_compile_options(-fsanitize=${GRAPHION_SANITIZER} -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=${GRAPHION_SANITIZER})
  # GCC's flow-sensitive warnings give false positives on sanitizer-instrumented code (seen in stage 3
  # inside libstdc++'s std::function/std::regex and memmove). Keep them visible, but not fatal, and only
  # for GCC sanitizer builds; the debug/release/clang builds still treat every warning as an error.
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    add_compile_options(-Wno-error=maybe-uninitialized -Wno-error=array-bounds)
  endif()
endif()

# ---- dependencies ----
find_package(Threads REQUIRED)
find_package(Drogon CONFIG REQUIRED)
find_package(fmt CONFIG REQUIRED)
find_package(CLI11 CONFIG REQUIRED)
find_package(GTest CONFIG REQUIRED)
find_package(benchmark CONFIG REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(MYSQLCLIENT REQUIRED IMPORTED_TARGET mysqlclient)   # system libmysqlclient (apt)
# libosmium is header-only; reading OSM files needs its compression and XML libraries.
find_path(OSMIUM_INCLUDE_DIR osmium/version.hpp REQUIRED)
find_package(EXPAT REQUIRED)
find_package(BZip2 REQUIRED)
find_package(ZLIB REQUIRED)
find_package(lz4 CONFIG REQUIRED)

# ---- core library: everything except main(), so tests and tools link the same code ----
add_library(graphion_core STATIC
  src/store/mysql.cpp
  src/store/db_pool.cpp
  src/util/worker_pool.cpp
  src/util/stats.cpp
  src/config/config.cpp
  src/util/build_info.cpp
  src/graph/geo.cpp
  src/graph/csr_graph.cpp
  src/graph/oracle.cpp
  src/obs/metrics.cpp
  src/store/graph_store.cpp
  src/cache/block.cpp
  src/cache/qsbr.cpp
  src/cache/route_cache.cpp
  src/search/adjacency.cpp
  src/search/dijkstra.cpp
  src/service/route_service.cpp
)
target_include_directories(graphion_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(graphion_core PUBLIC PkgConfig::MYSQLCLIENT fmt::fmt CLI11::CLI11 Threads::Threads)
set_property(SOURCE src/util/build_info.cpp APPEND PROPERTY COMPILE_DEFINITIONS
  GRAPHION_STAGE=8
  GRAPHION_BUILD_TYPE="${CMAKE_BUILD_TYPE}"
  GRAPHION_SANITIZER_NAME="${GRAPHION_SANITIZER}")

# ---- server ----
add_executable(graphion-server src/main.cpp src/api/health.cpp src/api/route_api.cpp)
target_link_libraries(graphion-server PRIVATE graphion_core Drogon::Drogon)

# ---- ingest library: OSM -> graph, export, DB load (offline only; the server never links osmium) ----
add_library(graphion_ingest STATIC
  src/ingest/osm_rules.cpp
  src/ingest/scc.cpp
  src/ingest/build_graph.cpp
  src/ingest/export.cpp
  src/ingest/db_loader.cpp
)
target_include_directories(graphion_ingest SYSTEM PUBLIC ${OSMIUM_INCLUDE_DIR})
target_link_libraries(graphion_ingest PUBLIC graphion_core EXPAT::EXPAT BZip2::BZip2 ZLIB::ZLIB lz4::lz4)

# ---- tools ----
add_executable(dbprobe tools/dbprobe.cpp)
target_link_libraries(dbprobe PRIVATE graphion_core)
add_executable(ingest tools/ingest.cpp)
target_link_libraries(ingest PRIVATE graphion_ingest)
add_executable(load_graph tools/load_graph.cpp)
target_link_libraries(load_graph PRIVATE graphion_ingest)
add_executable(adjprobe tools/adjprobe.cpp)
target_link_libraries(adjprobe PRIVATE graphion_core)
add_executable(update_bench tools/update_bench.cpp)
target_link_libraries(update_bench PRIVATE graphion_core)
add_executable(cache_sweep tools/cache_sweep.cpp)
target_link_libraries(cache_sweep PRIVATE graphion_core)
add_executable(route_bench tools/route_bench.cpp)
target_link_libraries(route_bench PRIVATE graphion_core)

# ---- load generator (stage 4): independent of the server code except for being HTTP-compatible ----
add_library(graphion_loadgen STATIC
  src/loadgen/histogram.cpp
  src/loadgen/http.cpp
  src/loadgen/workload.cpp
  src/loadgen/engine.cpp
)
target_include_directories(graphion_loadgen PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(graphion_loadgen PUBLIC Threads::Threads fmt::fmt)
add_executable(loadgen tools/loadgen.cpp)
target_link_libraries(loadgen PRIVATE graphion_loadgen CLI11::CLI11)
# Offline replay of E1's request streams (distinct pairs per phase), to explain the server's counts.
add_executable(e1_replay tools/e1_replay.cpp)
target_link_libraries(e1_replay PRIVATE graphion_loadgen)

# Paths used by tests to find fixtures, the schema and the shared OSM extract.
set(GRAPHION_TEST_DEFS
  GRAPHION_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
  GRAPHION_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")

# ---- tests ----
enable_testing()
include(GoogleTest)

add_executable(unit_tests
  tests/unit/test_blocking_pool.cpp
  tests/unit/test_worker_pool.cpp
  tests/unit/test_stats.cpp
  tests/unit/test_config.cpp
  tests/unit/test_geo.cpp
  tests/unit/test_csr_graph.cpp
  tests/unit/test_osm_rules.cpp
  tests/unit/test_scc.cpp
  tests/unit/test_ingest_fixture.cpp
  tests/unit/test_metrics.cpp
  tests/unit/test_caches.cpp
  tests/unit/test_dijkstra.cpp
  tests/unit/test_stale_fill_race.cpp
  tests/unit/test_loadgen_parts.cpp
  tests/unit/test_block_cache.cpp
  tests/unit/test_sharded_cache.cpp
  tests/unit/test_qsbr.cpp
)
target_link_libraries(unit_tests PRIVATE graphion_ingest graphion_loadgen GTest::gtest GTest::gtest_main)
target_compile_definitions(unit_tests PRIVATE ${GRAPHION_TEST_DEFS})
# A GTEST_SKIP() exits with status 0; without this, ctest would count a skipped test as passed.
gtest_discover_tests(unit_tests PROPERTIES LABELS unit SKIP_REGULAR_EXPRESSION "\\[  SKIPPED \\]")

add_executable(integration_tests tests/integration/test_mysql.cpp tests/integration/test_db_pool.cpp
                                 tests/integration/test_load_graph.cpp tests/integration/test_route_service.cpp
                                 tests/integration/test_changelog.cpp)
target_link_libraries(integration_tests PRIVATE graphion_ingest GTest::gtest GTest::gtest_main)
target_compile_definitions(integration_tests PRIVATE ${GRAPHION_TEST_DEFS})
# Integration tests share one MySQL database (graphion_test) and several of them drop/reload its tables;
# ctest runs tests in parallel processes, so they hold a common resource lock and never overlap.
gtest_discover_tests(integration_tests PROPERTIES LABELS integration SKIP_REGULAR_EXPRESSION "\\[  SKIPPED \\]"
                     RESOURCE_LOCK graphion_test_db)

# Tests on the real IITB extract (skipped if data/iitb.osm is absent). Slower: whole-graph checks.
add_executable(data_tests tests/data/test_real_graph.cpp tests/data/test_real_routes.cpp)
target_link_libraries(data_tests PRIVATE graphion_ingest GTest::gtest GTest::gtest_main)
target_compile_definitions(data_tests PRIVATE ${GRAPHION_TEST_DEFS})
gtest_discover_tests(data_tests PROPERTIES LABELS data SKIP_REGULAR_EXPRESSION "\\[  SKIPPED \\]"
                     DISCOVERY_TIMEOUT 60)

# Load-generator validation against a stub server. Timing-sensitive: run alone (RUN_SERIAL) so other
# tests do not steal CPU while it measures.
add_executable(loadgen_tests tests/loadgen/test_engine.cpp)
target_link_libraries(loadgen_tests PRIVATE graphion_loadgen GTest::gtest GTest::gtest_main)
gtest_discover_tests(loadgen_tests PROPERTIES LABELS loadgen RUN_SERIAL TRUE)

# ---- benchmarks ----
add_executable(bench_pools bench/bench_pools.cpp)
target_link_libraries(bench_pools PRIVATE graphion_core benchmark::benchmark)
add_executable(bench_adj_cache bench/bench_adj_cache.cpp)
target_link_libraries(bench_adj_cache PRIVATE graphion_core benchmark::benchmark)
