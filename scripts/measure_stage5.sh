#!/usr/bin/env bash
# Stage 5 experiments. Writes evidence/*.json. Takes ~35 minutes.
#   Part A (in process, one thread, route cache off): E2 per-node vs block at EQUAL node capacity,
#          shared cache (steady state) and cold-per-route (refetch / thrashing cliff), on the Hilbert
#          graph (`graphion`) and the same graph in OSM-id order (`graphion_osm`, E2b).
#   Part B (HTTP, open-loop load generator): stage 4's E1 and E3a rerun with the block cache, for
#          before/after against stage 4 (same machine, same seeds).
# Requires: release build, MySQL up, `graphion` loaded (scripts/build_graph.sh) and `graphion_osm`
# loaded (scripts/build_osm_order_db.sh).
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
B=build/release
OUT=evidence
mkdir -p "$OUT"
rm -f "$OUT"/*.json
bash scripts/env_info.sh > "$OUT/environment.md"

CAPS=256,512,1024,2048,3072,4096,5120,6144,8192,11648   # nodes; 11,648 = 91 blocks >= the whole graph
SWEEP="taskset -c 0-7 $B/cache_sweep --verify 20 --seed 42"
H="--dir graph_out --db-name graphion"
O="--dir graph_out_osm --db-name graphion_osm"

echo "== A1: per-node cache, shared (steady state), Hilbert graph"
$SWEEP $H --granularity node --mode shared --capacities 512,1024,2048,4096,6144,8192,11648 --warmup 20 --routes 100 \
  --out "$OUT/a1_node_shared.json"
echo "== A2: per-node cache, cold per route (one point: capacity cannot matter, see report)"
$SWEEP $H --granularity node --mode cold --capacities 2048 --routes 50 --out "$OUT/a2_node_cold.json"
echo "== A3: block cache, shared, Hilbert"
$SWEEP $H --granularity block --mode shared --capacities $CAPS --warmup 50 --routes 200 --out "$OUT/a3_block_shared_hilbert.json"
echo "== A4: block cache, cold per route, Hilbert"
$SWEEP $H --granularity block --mode cold --capacities $CAPS --routes 200 --out "$OUT/a4_block_cold_hilbert.json"
echo "== A5: block cache, shared, OSM order"
$SWEEP $O --granularity block --mode shared --capacities $CAPS --warmup 50 --routes 200 --out "$OUT/a5_block_shared_osm.json"
echo "== A6: block cache, cold per route, OSM order"
$SWEEP $O --granularity block --mode cold --capacities $CAPS --routes 200 --out "$OUT/a6_block_cold_osm.json"

# ---------------------------------------------------------------- Part B: HTTP
LGBIN="taskset -c 8-15 $B/loadgen"
LG="$LGBIN --threads 4"
PID=""
start_server() {
  taskset -c 0-7 "$B/graphion-server" --port 8080 --io-threads 4 --db-pool-size 16 --enable-debug "$@" \
    > "$OUT/server_last.log" 2>&1 &
  PID=$!
  for _ in $(seq 1 100); do curl -fs http://127.0.0.1:8080/healthz >/dev/null && return 0; sleep 0.1; done
  echo "server did not start" >&2; cat "$OUT/server_last.log" >&2; exit 1
}
stop_server() { kill -TERM "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true; PID=""; }
trap 'stop_server' EXIT

echo "== B1: E1 with the block cache (default: 2,048 blocks), same pool and seeds as stage 4"
start_server
curl -fs http://127.0.0.1:8080/v1/graph > "$OUT/b_server_graph_info.json"
for P in cold:7 warm:8 warm2:9; do
  $LG --mode open --rate 20 --warmup 0 --duration 60 --timeout 120 --workload zipf --pool 200 --pool-seed 21 \
    --zipf-s 1.0 --seed "${P#*:}" --timeline --out "$OUT/b1_e1_block_${P%%:*}.json"
done
stop_server

echo "== B2: E3a with the block cache (2,048 blocks = whole graph), uniform, fresh server, no warm-up pass"
start_server
$LG --mode step --rates 50,100,200,300,350,400,450,500 --conns 64 --warmup 3 --duration 15 --timeout 120 \
  --workload uniform --seed 1100 --out "$OUT/b2_e3a_block2048.json"
stop_server

echo "== B3: E3a at EQUAL memory with v1: 16 blocks = 2,048 nodes, uniform"
start_server --adj-entries 16
$LG --mode step --rates 5,10,20,40,60,80,100,120 --conns 64 --warmup 5 --duration 20 --timeout 120 \
  --workload uniform --seed 1200 --out "$OUT/b3_e3a_block16.json"
stop_server

trap - EXIT
echo "done"
