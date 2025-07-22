#!/usr/bin/env bash
# Produces stage 1's numbers into evidence/. Requires: release preset built, MySQL up (scripts/db_up.sh).
#
#   1. environment.md     machine/software description
#   2. dbprobe.json       MySQL round-trip latencies (connect, ping, text vs prepared, PK lookup)
#   3. bench_pools.json   pool acquire/release and worker hand-off microbenchmarks
#   4. wrk_*.txt          HTTP throughput/latency of /healthz (event loop only) and /readyz (worker + DB ping)
#
# CPU placement: server on CPUs 0-7, wrk on CPUs 8-15. MySQL runs in Docker Desktop, which shares the
# same WSL2 VM, so it competes for the same CPUs; recorded as a caveat in NUMBERS.md.
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
B=build/release
OUT=evidence
mkdir -p "$OUT"

[ -x "$B/graphion-server" ] || { echo "build the release preset first: scripts/build.sh release" >&2; exit 1; }

echo "[1/4] environment"
bash scripts/env_info.sh > "$OUT/environment.md"

echo "[2/4] dbprobe (MySQL round trips)"
taskset -c 0-7 "$B/dbprobe" --iterations 20000 --warmup 2000 --connects 200 > "$OUT/dbprobe.json"
cat "$OUT/dbprobe.json"

echo "[3/4] microbenchmarks"
taskset -c 0-15 "$B/bench_pools" --benchmark_repetitions=5 --benchmark_report_aggregates_only=true \
  --benchmark_out="$OUT/bench_pools.json" --benchmark_out_format=json | tee "$OUT/bench_pools.txt"

echo "[4/4] HTTP floor with wrk (closed-loop tool: numbers are an upper bound on throughput, not SLO latencies)"
taskset -c 0-7 "$B/graphion-server" --port 8080 --io-threads 4 --workers 8 --db-pool-size 16 --db-prewarm 8 \
  > "$OUT/server.log" 2>&1 &
SERVER_PID=$!
trap 'kill $SERVER_PID 2>/dev/null || true' EXIT
for _ in $(seq 1 50); do curl -fs http://127.0.0.1:8080/healthz >/dev/null && break; sleep 0.1; done
curl -fs http://127.0.0.1:8080/readyz && echo

for c in 16 64 256; do
  echo "--- /healthz, $c connections"
  taskset -c 8-15 wrk -t4 -c"$c" -d15s --latency http://127.0.0.1:8080/healthz | tee "$OUT/wrk_healthz_c$c.txt"
done
for c in 8 32; do
  echo "--- /readyz, $c connections"
  taskset -c 8-15 wrk -t4 -c"$c" -d15s --latency http://127.0.0.1:8080/readyz | tee "$OUT/wrk_readyz_c$c.txt"
done
curl -fs http://127.0.0.1:8080/debug/pools > "$OUT/pools_after_load.json"; echo
kill -TERM $SERVER_PID
wait $SERVER_PID || true
trap - EXIT
echo "done; raw outputs in $OUT/"
