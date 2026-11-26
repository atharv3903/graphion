#!/usr/bin/env bash
# Stage 7 follow-up after adding quiescent points inside searches (every 256 lookups):
#   - small caches under 8 threads (where long grace periods made QSBR stop caching)
#   - whole graph cached, 1 and 8 threads (the cost of the quiescent points)
#   - HTTP SLO search, 8 workers
#   - the global-mutex microbenchmark alone (its 1-thread number differed between stage 6 and 7 runs)
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
B=build/release
OUT=evidence
SWEEP="taskset -c 0-7 $B/cache_sweep --verify 20 --dir graph_out --db-name graphion --granularity block --mode shared"
$SWEEP --impl qsbr --threads 8 --capacities 2048,6144 --warmup 50 --routes 400 --seed 42 --out "$OUT/e7b_qsbr_q256.json"
$SWEEP --impl qsbr --no-coalesce --threads 8 --capacities 2048,6144 --warmup 50 --routes 400 --seed 42 \
  --out "$OUT/e7b_qsbr_q256_nocoalesce.json"
for T in 1 8; do
  $SWEEP --impl qsbr --threads $T --capacities 11648 --warmup 200 --routes 4000 --seed 42 --out "$OUT/e7b_qsbr_q256_t$T.json"
done
taskset -c 0-15 $B/bench_adj_cache --benchmark_filter='BM_Global|BM_Qsbr' --benchmark_repetitions=3 \
  --benchmark_report_aggregates_only=true --benchmark_out="$OUT/e7b_bench_global_qsbr.json" --benchmark_out_format=json > /dev/null

LG="taskset -c 8-15 $B/loadgen --threads 4"
taskset -c 0-7 "$B/graphion-server" --port 8080 --io-threads 4 --db-pool-size 16 --workers 8 > "$OUT/server_last.log" 2>&1 &
PID=$!
trap 'kill -TERM $PID 2>/dev/null || true; wait $PID 2>/dev/null || true' EXIT
for _ in $(seq 1 100); do curl -fs http://127.0.0.1:8080/healthz >/dev/null && break; sleep 0.1; done
$LG --mode open --rate 100 --warmup 0 --duration 8 --workload uniform --seed 999 > /dev/null
$LG --mode search --slo-p99-ms 20 --lo 500 --hi 14000 --search-iters 8 --conns 64 --warmup 2 --duration 10 \
  --workload uniform --seed 3300 --out "$OUT/e7b_h_qsbr_w8_slo.json"
echo done
