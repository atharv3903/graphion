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
