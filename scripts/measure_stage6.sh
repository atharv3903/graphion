#!/usr/bin/env bash
# Stage 6 experiments (#4 sharded cache, sampled promotion, miss coalescing). Writes evidence/*. ~25 min.
#   E4a  microbenchmark: lookup throughput vs threads, global mutex vs sharded variants (no DB)
#   E4b  in process, whole graph cached: routes/s and latency vs search threads, per implementation
#   E5   miss coalescing: duplicate loads on a cold start; DB queries at small capacities under 8 threads
#   H    HTTP: throughput-latency steps and SLO search, global (stage 5) vs sharded, 8 workers and 1
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
B=build/release
OUT=evidence
mkdir -p "$OUT"
rm -f "$OUT"/*.json
bash scripts/env_info.sh > "$OUT/environment.md"

echo "== E4a: lookup microbenchmark (CPUs 0-15)"
taskset -c 0-15 $B/bench_adj_cache --benchmark_repetitions=3 --benchmark_report_aggregates_only=true \
  --benchmark_out="$OUT/e4a_bench_adj_cache.json" --benchmark_out_format=json > /dev/null

SWEEP="taskset -c 0-7 $B/cache_sweep --verify 20 --dir graph_out --db-name graphion --granularity block --mode shared"

echo "== E4b: whole graph cached (91 blocks), routes/s vs threads"
for T in 1 2 4 8; do
  $SWEEP --impl global --threads $T --capacities 11648 --warmup 200 --routes 4000 --seed 42 --out "$OUT/e4b_global_t$T.json"
  $SWEEP --impl sharded --no-sampled-promotion --threads $T --capacities 11648 --warmup 200 --routes 4000 --seed 42 \
    --out "$OUT/e4b_sharded_exact_t$T.json"
  $SWEEP --impl sharded --threads $T --capacities 11648 --warmup 200 --routes 4000 --seed 42 --out "$OUT/e4b_sharded_t$T.json"
  $SWEEP --impl sharded --shards 1 --threads $T --capacities 11648 --warmup 200 --routes 4000 --seed 42 \
    --out "$OUT/e4b_oneshard_t$T.json"
done

echo "== E5a: cold start, 8 threads, whole-graph capacity: duplicate block loads (ideal = 91)"
for S in 42 43 44; do
  $SWEEP --impl global --threads 8 --capacities 11648 --warmup 0 --routes 400 --seed $S --out "$OUT/e5a_global_s$S.json"
  $SWEEP --impl sharded --no-coalesce --threads 8 --capacities 11648 --warmup 0 --routes 400 --seed $S \
    --out "$OUT/e5a_sharded_nocoalesce_s$S.json"
  $SWEEP --impl sharded --threads 8 --capacities 11648 --warmup 0 --routes 400 --seed $S --out "$OUT/e5a_sharded_s$S.json"
done

echo "== E5b: small caches under 8 threads (stage 5 C1: global 3,323 DB q/route at 16 blocks)"
$SWEEP --impl global --threads 8 --capacities 2048,6144 --warmup 50 --routes 400 --seed 42 --out "$OUT/e5b_global.json"
$SWEEP --impl sharded --shards 1 --no-coalesce --threads 8 --capacities 2048,6144 --warmup 50 --routes 400 --seed 42 \
  --out "$OUT/e5b_oneshard_nocoalesce.json"
$SWEEP --impl sharded --shards 1 --threads 8 --capacities 2048,6144 --warmup 50 --routes 400 --seed 42 \
  --out "$OUT/e5b_oneshard_coalesce.json"
$SWEEP --impl sharded --threads 8 --capacities 2048,6144 --warmup 50 --routes 400 --seed 42 --out "$OUT/e5b_sharded16_coalesce.json"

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

STEPS8=300,500,700,900,1100,1300,1500,1800,2200
STEPS1=400,700,1000,1300,1600,1900,2200
for IMPL in global sharded; do
  echo "== H1/H2: $IMPL, 8 workers, uniform steps"
  start_server --adj-cache $IMPL --workers 8
  warm_graph
  $LG --mode step --rates $STEPS8 --conns 64 --warmup 3 --duration 15 --workload uniform --seed 2000 \
    --out "$OUT/h_${IMPL}_w8.json"
  $LG --mode search --slo-p99-ms 20 --lo 100 --hi 4000 --search-iters 7 --conns 64 --warmup 2 --duration 10 \
    --workload uniform --seed 2100 --out "$OUT/h_${IMPL}_w8_slo.json"
  stop_server
  echo "== H3: $IMPL, 1 worker"
  start_server --adj-cache $IMPL --workers 1
  warm_graph
  $LG --mode step --rates $STEPS1 --conns 64 --warmup 3 --duration 15 --workload uniform --seed 2200 \
    --out "$OUT/h_${IMPL}_w1.json"
  stop_server
done

trap - EXIT
echo "done"
