# Graphion

Graphion is a C++20 routing engine for the OpenStreetMap road network around IIT Bombay.
The engine was rebuilt from the original [Go course prototype](https://github.com/atharv3903/graphion).

The commit dates reconstruct the July–November 2025 course timeline. The saved C++ implementation,
map extract, and benchmark results come from the November 2026 rebuild.

The bundled road extract is © OpenStreetMap contributors under the
[Open Database License 1.0](https://opendatacommons.org/licenses/odbl/1-0/).
[Data provenance](data/SOURCE.md) records the source, fetch date, query, and checksum.

## Build

Use a Linux C++20 toolchain, CMake 3.25 or newer, Ninja, pkg-config, and the MySQL client
headers and library. Use a bootstrapped [vcpkg checkout](https://github.com/microsoft/vcpkg)
for the dependencies in `vcpkg.json`.

```sh
export VCPKG_ROOT=/path/to/vcpkg
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
```

## Run locally

The database helper uses Docker Compose and creates a local `deploy/.env`.
Source the generated environment before running database-backed tests.

```sh
bash scripts/db_up.sh
source scripts/env.sh
```

Load the bundled road network into the local database.

```sh
bash scripts/build_graph.sh release
ctest --preset release --output-on-failure
```

Start the server on localhost and query a route by graph node ID.

```sh
build/release/graphion-server --host 127.0.0.1 --port 8080
curl -fsS 'http://127.0.0.1:8080/v1/route?src=100&dst=9000'
```

The route cache sits in front of a QSBR adjacency cache. On a miss, MySQL returns the
Hilbert-ordered adjacency block used by early-terminating Dijkstra. MySQL records edge
updates in a durable changelog that each server tails. A request with `min_epoch`
can wait for a previously committed update to become visible on that server.

Run `bash scripts/migrate_stage8.sh` when reusing a graph loaded from an earlier tag.
Run `bash scripts/smoke_stage8.sh` against a disposable local database. It starts two servers.

## Recorded results

- The imported graph contains 11,595 nodes and 24,662 edges.
- The block cache cut a measured cold-route DB query count from 6,053 to 54.
- QSBR reached 13,494 routes per second at eight threads. The HTTP benchmark
  held p99 latency at or below 20 ms up to roughly 9,700 requests per second.
- The cross-server changelog propagated commits in about 28 ms on average with
  50 ms polling and showed no sequence gaps in the archived experiment.

The [benchmark data](evidence/) records the measured runs. Each stage tag marks
a checkpoint in the routing, cache, or changelog implementation.
