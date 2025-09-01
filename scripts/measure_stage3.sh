#!/usr/bin/env bash
# Produces stage 3's numbers into evidence/. Requires: release preset built, MySQL up, graph loaded
# (bash scripts/build_graph.sh release).
#
#   environment.md                 machine/software
#   route_bench_adj<N>.json        in-process routing, 4 cache phases, adjacency cache of N entries
#   http_smoke.txt                 route -> update -> route -> metrics through the real HTTP server
#   wrk_route_cached.txt           HTTP throughput when the route cache answers (event-loop path)
#   stale_fill_race.txt            the deterministic race test, with and without the fix
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
B=build/release
OUT=evidence
mkdir -p "$OUT"
[ -x "$B/route_bench" ] || { echo "build the release preset first" >&2; exit 1; }

echo "[1/5] environment"
bash scripts/env_info.sh > "$OUT/environment.md"

echo "[2/5] stale-fill race test"
"$B/unit_tests" --gtest_filter='StaleFillRace.*' > "$OUT/stale_fill_race.txt" 2>&1
tail -4 "$OUT/stale_fill_race.txt"

echo "[3/5] in-process routing: adjacency cache size sweep (8 threads, 500 routes per phase)"
for N in 2048 512 8192 16384; do
  echo "--- adj_entries=$N"
  taskset -c 0-7 "$B/route_bench" --dir graph_out --pairs 500 --threads 8 --adj-entries "$N" --verify 50 \
    > "$OUT/route_bench_adj$N.json"
  grep -o '"phase":"[a-z_]*","routes":[0-9]*,"wall_s":[0-9.]*,"routes_per_s":[0-9.]*' "$OUT/route_bench_adj$N.json"
  grep -o '"db_queries_per_1k_routes":[0-9.]*,"adj_hit_ratio":[0-9.]*' "$OUT/route_bench_adj$N.json"
done

echo "[4/5] HTTP smoke test"
taskset -c 0-7 "$B/graphion-server" --port 8080 --io-threads 4 --workers 8 --db-pool-size 16 --enable-debug \
  > "$OUT/server.log" 2>&1 &
PID=$!
trap 'kill $PID 2>/dev/null || true' EXIT
for _ in $(seq 1 100); do curl -fs http://127.0.0.1:8080/healthz >/dev/null && break; sleep 0.1; done
{
  echo "## GET /v1/graph"; curl -s http://127.0.0.1:8080/v1/graph; echo
  echo "## first route 100 -> 9000 (computed)"; curl -s 'http://127.0.0.1:8080/v1/route?src=100&dst=9000' | cut -c1-600; echo
  echo "## same route again (route cache)"; curl -s 'http://127.0.0.1:8080/v1/route?src=100&dst=9000' | grep -o '"cache":"[a-z_]*"'
  EDGE=$(curl -s 'http://127.0.0.1:8080/v1/route?src=100&dst=9000' | grep -o '"path":\[[0-9,]*' | cut -d'[' -f2 | cut -d, -f1-2)
  SRC=${EDGE%,*}; DST=${EDGE#*,}
  EID=$(docker exec -e MYSQL_PWD="$GRAPHION_DB_PASSWORD" graphion-mysql mysql -ugraphion graphion -N \
        -e "SELECT edge_id FROM edges WHERE src_node=$SRC AND dst_node=$DST LIMIT 1")
  echo "## close the first road on that route: edge $EID ($SRC -> $DST)"
  curl -s -X POST -H 'Content-Type: application/json' -d '{"closed":true}' "http://127.0.0.1:8080/v1/edges/$EID"; echo
  echo "## route again (epoch bumped -> recomputed, must avoid edge $EID)"
  curl -s 'http://127.0.0.1:8080/v1/route?src=100&dst=9000' | cut -c1-600; echo
  echo "## reopen the road"
  curl -s -X POST -H 'Content-Type: application/json' -d '{"closed":false}' "http://127.0.0.1:8080/v1/edges/$EID"; echo
  echo "## bad requests"
  curl -s -w ' [%{http_code}]' 'http://127.0.0.1:8080/v1/route?src=abc&dst=1'; echo
  curl -s -w ' [%{http_code}]' 'http://127.0.0.1:8080/v1/route?src=1&dst=99999999'; echo
  curl -s -w ' [%{http_code}]' -X POST -d '{"speed_kmph":0}' -H 'Content-Type: application/json' "http://127.0.0.1:8080/v1/edges/$EID"; echo
  echo "## /metrics (excerpt)"
  curl -s http://127.0.0.1:8080/metrics | grep -E '^graphion_(route_requests|db_adj_queries|adj_cache_total|route_cache_total|edge_updates|graph_epoch|adj_cache_stale)'
} > "$OUT/http_smoke.txt" 2>&1
cat "$OUT/http_smoke.txt"

echo "[5/5] HTTP throughput on the cached-route path (wrk, closed loop)"
curl -s 'http://127.0.0.1:8080/v1/route?src=100&dst=9000' > /dev/null  # make sure it is cached
taskset -c 8-15 wrk -t4 -c64 -d15s --latency 'http://127.0.0.1:8080/v1/route?src=100&dst=9000' | tee "$OUT/wrk_route_cached.txt"
kill -TERM $PID; wait $PID || true
trap - EXIT
echo "done"
