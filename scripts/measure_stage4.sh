#!/usr/bin/env bash
# Stage 4 experiments through HTTP with the open-loop load generator. Writes evidence/*.json.
# Requires: release build, MySQL up, graph loaded. Takes ~30 minutes.
#
# Placement: server on CPUs 0-7, loadgen on CPUs 8-15 (4 threads), MySQL in Docker on the same VM.
#
# Seeds: every loadgen run against the same server process uses a different --seed (request order),
# and step/search modes add the step index, so no run replays pairs an earlier run already cached.
# Zipf runs that must share popular routes (E1 cold/warm, E3d prefill/steps) share --pool-seed.
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
B=build/release
OUT=evidence
mkdir -p "$OUT"
LGBIN="taskset -c 8-15 $B/loadgen"
LG="$LGBIN --threads 4"
PID=""

start_server() {  # args: extra server flags
  taskset -c 0-7 "$B/graphion-server" --port 8080 --io-threads 4 --db-pool-size 16 --enable-debug "$@" \
    > "$OUT/server_last.log" 2>&1 &
  PID=$!
  for _ in $(seq 1 100); do curl -fs http://127.0.0.1:8080/healthz >/dev/null && return 0; sleep 0.1; done
  echo "server did not start" >&2; cat "$OUT/server_last.log" >&2; exit 1
}
stop_server() { kill -TERM "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true; PID=""; }
trap 'stop_server' EXIT
warm_graph() {  # fill a whole-graph adjacency cache (not recorded)
  $LG --mode open --rate 100 --warmup 0 --duration 12 --workload uniform --seed 999 > /dev/null
}
reset_speeds() {
  docker exec -e MYSQL_PWD="$GRAPHION_DB_PASSWORD" graphion-mysql mysql -ugraphion graphion \
    -e "UPDATE edges SET cur_speed_kmph = base_speed_kmph, closed = 0 WHERE cur_speed_kmph <> base_speed_kmph OR closed <> 0"
}

rm -f "$OUT"/*.json
bash scripts/env_info.sh > "$OUT/environment.md"

echo "== E1: DB reads cold -> warm -> warm2 through HTTP (v1 config: 2,048 per-node entries, route cache on)"
echo "   same pool of 200 popular pairs (pool-seed 21) in all three phases, different request order"
start_server
for P in cold:7 warm:8 warm2:9; do
  $LG --mode open --rate 20 --warmup 0 --duration 60 --timeout 120 --workload zipf --pool 200 --pool-seed 21 \
    --zipf-s 1.0 --seed "${P#*:}" --timeline --out "$OUT/e1_zipf_${P%%:*}.json"
done
stop_server

echo "== E3a: v1 config, uniform random routes, rate steps (60 s each: enough samples for p95)"
start_server
$LG --mode step --rates 1,2,3,4,5,6,8 --warmup 5 --duration 60 --timeout 180 --workload uniform --seed 100 \
  --out "$OUT/e3a_v1_uniform.json"
stop_server

echo "== E3b: whole graph cached (16,384 entries), 8 workers, uniform"
start_server --adj-entries 16384 --workers 8
warm_graph
$LG --mode step --rates 50,100,150,200,250,300,350,400,450,500 --conns 64 --warmup 3 --duration 15 --workload uniform \
  --seed 200 --out "$OUT/e3b_cached_w8.json"

echo "== E8: closed vs open loop at the same throughput (same server)"
$LGBIN --threads 1 --conns 8 --mode closed --warmup 3 --duration 30 --workload uniform --seed 300 --out "$OUT/e8_closed.json"
RATE=$(grep -oE '"achieved_rate":[0-9.]+' "$OUT/e8_closed.json" | head -1 | cut -d: -f2)
echo "closed-loop throughput: $RATE req/s -> open loop at the same rate"
$LG --mode open --rate "$RATE" --conns 64 --warmup 3 --duration 30 --workload uniform --seed 400 --out "$OUT/e8_open.json"
stop_server

echo "== E3c: whole graph cached, ONE worker, uniform"
start_server --adj-entries 16384 --workers 1
warm_graph
$LG --mode step --rates 200,400,600,800,1000,1200,1400,1600 --conns 64 --warmup 3 --duration 15 --workload uniform \
  --seed 500 --out "$OUT/e3c_cached_w1.json"
echo "== SLO search: highest rate with p99 <= 20 ms (1 worker, whole graph cached)"
$LG --mode search --slo-p99-ms 20 --lo 100 --hi 3000 --search-iters 6 --conns 64 --warmup 2 --duration 10 \
  --workload uniform --seed 600 --out "$OUT/slo_search_w1.json"
stop_server

echo "== E3d: cached-route path (zipf pool of 100 pairs, pool-seed 31, prefilled)"
start_server --adj-entries 16384
warm_graph
$LG --mode open --rate 100 --warmup 0 --duration 30 --workload zipf --pool 100 --pool-seed 31 --seed 700 > /dev/null
$LG --mode step --rates 10000,20000,30000,40000,50000,60000,80000 --conns 64 --warmup 2 --duration 10 \
  --workload zipf --pool 100 --pool-seed 31 --seed 800 --out "$OUT/e3d_route_cache.json"
stop_server

echo "== Updates vs global epoch (whole graph cached, zipf pool 100, 300 req/s)"
start_server --adj-entries 16384
warm_graph
S=900
for U in 0 0.001 0.01 0.05; do
  $LG --mode open --rate 300 --warmup 5 --duration 30 --workload zipf --pool 100 --pool-seed 41 --seed "$S" \
    --updates "$U" --out "$OUT/updates_$U.json"
  S=$((S + 10))
done
stop_server
reset_speeds
echo "speeds restored to base values"

trap - EXIT
echo "done"
