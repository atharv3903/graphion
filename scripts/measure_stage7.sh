#!/usr/bin/env bash
# Stage 7 experiments (#5 QSBR: raw-pointer lookups, no read lock, no reference count). ~30 min.
#   E4b-a  microbenchmark: lookups/s vs threads, all variants incl. QSBR (no DB)
#   E4b-b  in process, whole graph cached: routes/s vs threads, global / sharded / qsbr
#   E6a    cold start with 8 threads (coalescing must still give 91 loads)
#   E6b    small caches under 8 threads: CLOCK + QSBR vs exact LRU; peak retired memory
#   H      HTTP: sharded vs qsbr, 8 workers (steps + SLO search) and 1 worker
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
B=build/release
OUT=evidence
mkdir -p "$OUT"
rm -f "$OUT"/*.json
bash scripts/env_info.sh > "$OUT/environment.md"

echo "== E4b-a: lookup microbenchmark (CPUs 0-15)"
taskset -c 0-15 $B/bench_adj_cache --benchmark_repetitions=3 --benchmark_report_aggregates_only=true \
  --benchmark_out="$OUT/e4ba_bench_adj_cache.json" --benchmark_out_format=json > /dev/null

SWEEP="taskset -c 0-7 $B/cache_sweep --verify 20 --dir graph_out --db-name graphion --granularity block --mode shared"

echo "== E4b-b: whole graph cached, routes/s vs threads"
for T in 1 2 4 8; do
  for I in global sharded qsbr; do
    $SWEEP --impl $I --threads $T --capacities 11648 --warmup 200 --routes 4000 --seed 42 --out "$OUT/e4bb_${I}_t$T.json"
  done
done

echo "== E6a: cold start, 8 threads (ideal 91 loads)"
for S in 42 43 44; do
  $SWEEP --impl qsbr --threads 8 --capacities 11648 --warmup 0 --routes 400 --seed $S --out "$OUT/e6a_qsbr_s$S.json"
done

echo "== E6b: small caches, 8 threads"
$SWEEP --impl qsbr --threads 8 --capacities 2048,6144 --warmup 50 --routes 400 --seed 42 --out "$OUT/e6b_qsbr.json"
$SWEEP --impl qsbr --no-coalesce --threads 8 --capacities 2048,6144 --warmup 50 --routes 400 --seed 42 \
  --out "$OUT/e6b_qsbr_nocoalesce.json"
$SWEEP --impl global --threads 8 --capacities 2048,6144 --warmup 50 --routes 400 --seed 42 --out "$OUT/e6b_global.json"
$SWEEP --impl sharded --shards 1 --no-sampled-promotion --threads 8 --capacities 2048,6144 --warmup 50 --routes 400 \
  --seed 42 --out "$OUT/e6b_oneshard_exact_coalesce.json"

# ---------------------------------------------------------------- HTTP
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
warm_graph() { $LG --mode open --rate 100 --warmup 0 --duration 8 --workload uniform --seed 999 > /dev/null; }
trap 'stop_server' EXIT

for IMPL in sharded qsbr; do
  echo "== H: $IMPL, 8 workers"
  start_server --adj-cache $IMPL --workers 8
  warm_graph
  $LG --mode step --rates 1000,2000,3000,4000,5000,6000 --conns 64 --warmup 3 --duration 15 --workload uniform \
    --seed 3000 --out "$OUT/h_${IMPL}_w8.json"
  $LG --mode search --slo-p99-ms 20 --lo 500 --hi 10000 --search-iters 8 --conns 64 --warmup 2 --duration 10 \
    --workload uniform --seed 3100 --out "$OUT/h_${IMPL}_w8_slo.json"
  stop_server
done
for IMPL in global qsbr; do
  echo "== H: $IMPL, 1 worker"
  start_server --adj-cache $IMPL --workers 1
  warm_graph
  $LG --mode step --rates 400,700,1000,1300,1600,1900 --conns 64 --warmup 3 --duration 15 --workload uniform \
    --seed 3200 --out "$OUT/h_${IMPL}_w1.json"
  stop_server
done

trap - EXIT
echo "done"
