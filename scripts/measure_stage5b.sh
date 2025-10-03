#!/usr/bin/env bash
# Stage 5, second run (added after the first run's B3 surprise: equal-memory block cache under 8
# concurrent searches needed ~3,400 DB queries/route over HTTP vs 630 single-threaded).
#   C1/C2: cache_sweep with 8 concurrent searches sharing the cache (block and per-node)
#   B3b:   B3 rerun at stage 4 E3a's exact rates, durations and seed (1..8 req/s, 60 s, seed 100),
#          so the equal-memory HTTP comparison with v1 is like for like (the first B3's steps above
#          its knee inherited the previous step's backlog and are not used)
# Writes evidence/c*.json and evidence/b3b_*.json; leaves the first run's files in place. ~20 min.
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
B=build/release
OUT=evidence
SWEEP="taskset -c 0-7 $B/cache_sweep --verify 20 --seed 42 --dir graph_out --db-name graphion --mode shared"

echo "== C1: block cache, 8 concurrent searches, Hilbert"
$SWEEP --granularity block --threads 8 --capacities 2048,4096,6144,8192,11648 --warmup 50 --routes 400 \
  --out "$OUT/c1_block_shared_8threads.json"
echo "== C2: per-node cache, 8 concurrent searches"
$SWEEP --granularity node --threads 8 --capacities 2048,6144 --warmup 20 --routes 200 \
  --out "$OUT/c2_node_shared_8threads.json"

LG="taskset -c 8-15 $B/loadgen --threads 4"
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

echo "== B3b: 16 blocks (= v1's 2,048 nodes), stage 4 E3a's exact steps and seed"
start_server --adj-entries 16
$LG --mode step --rates 1,2,3,4,5,6,8 --warmup 5 --duration 60 --timeout 180 --workload uniform --seed 100 \
  --out "$OUT/b3b_e3a_block16_v1steps.json"
stop_server
trap - EXIT
echo "done"
