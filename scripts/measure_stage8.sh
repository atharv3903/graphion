#!/usr/bin/env bash
# Stage 8 experiments (E13, #6 durable changelog). Writes evidence/*. ~20 min. Restores base speeds.
#   E13a  update throughput: one edge vs batches of 10/100 per transaction, 1 vs 8 writers
#   E13b  commit-to-visible lag across two server processes (tail interval 50 ms and 10 ms) and
#         read-your-writes latency with min_epoch
#   E13c  route-cache hit ratio and latency under 1 / 5 / 20 % writes (global epoch), one server
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
B=build/release
OUT=evidence
mkdir -p "$OUT"
rm -f "$OUT"/*.json
bash scripts/env_info.sh > "$OUT/environment.md"
reset_speeds() {
  docker exec -e MYSQL_PWD="$GRAPHION_DB_PASSWORD" graphion-mysql mysql -ugraphion graphion \
    -e "UPDATE edges SET cur_speed_kmph = base_speed_kmph, closed = 0 WHERE cur_speed_kmph <> base_speed_kmph OR closed <> 0"
}

echo "== E13a: update throughput"
UB="taskset -c 0-7 $B/update_bench"
$UB --threads 1 --batch 1 --txns 2000 --out "$OUT/e13a_t1_b1.json"
$UB --threads 8 --batch 1 --txns 4000 --out "$OUT/e13a_t8_b1.json"
$UB --threads 1 --batch 10 --txns 400 --out "$OUT/e13a_t1_b10.json"
$UB --threads 8 --batch 10 --txns 800 --out "$OUT/e13a_t8_b10.json"
$UB --threads 1 --batch 100 --txns 100 --out "$OUT/e13a_t1_b100.json"
$UB --threads 8 --batch 100 --txns 200 --out "$OUT/e13a_t8_b100.json"
reset_speeds

PIDS=()
start() {  # port, extra flags...
  local port=$1; shift
  taskset -c 0-7 "$B/graphion-server" --port "$port" --io-threads 2 --db-pool-size 16 --enable-debug "$@" \
    > "$OUT/server_$port.log" 2>&1 &
  PIDS+=($!)
  for _ in $(seq 1 100); do curl -fs "http://127.0.0.1:$port/healthz" >/dev/null && return 0; sleep 0.1; done
  echo "server $port did not start" >&2; exit 1
}
stop_all() { for p in "${PIDS[@]}"; do kill -TERM "$p" 2>/dev/null || true; done; for p in "${PIDS[@]}"; do wait "$p" 2>/dev/null || true; done; PIDS=(); }
trap 'stop_all' EXIT

for TI in 50 10; do
  echo "== E13b: two servers, tail interval $TI ms"
  start 8080 --tail-interval-ms "$TI"
  start 8081 --tail-interval-ms "$TI"
  python3 scripts/lag_probe.py --a 8080 --b 8081 --n 200 --gap 0.05 --label "tail_${TI}ms" --out "$OUT/e13b_tail${TI}.json"
  curl -s http://127.0.0.1:8081/metrics | grep -E '^graphion_tailer_lag_seconds|^graphion_changelog_gaps_total' \
    > "$OUT/e13b_tail${TI}_b_metrics.txt"
  stop_all
  reset_speeds
done

echo "== E13c: route-cache hit ratio under writes (zipf pool 100, 300 req/s, whole graph cached)"
LG="taskset -c 8-15 $B/loadgen --threads 4"
start 8080
$LG --mode open --rate 100 --warmup 0 --duration 8 --workload uniform --seed 999 > /dev/null
S=4000
for U in 0 0.01 0.05 0.2; do
  $LG --mode open --rate 300 --warmup 5 --duration 30 --workload zipf --pool 100 --pool-seed 41 --seed "$S" \
    --updates "$U" --out "$OUT/e13c_updates_$U.json"
  S=$((S + 10))
done
curl -s http://127.0.0.1:8080/metrics | grep -E '^graphion_(tailer_lag_seconds_(sum|count)|changelog_gaps_total|applied_epoch)' \
  > "$OUT/e13c_metrics.txt"
stop_all
reset_speeds
trap - EXIT
echo "done"
