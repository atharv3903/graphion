#!/usr/bin/env bash
# Stage 8 smoke test: two server processes on one database.
#   A (8080) takes an update; B (8081) must reflect it via its own changelog tailer.
# Restores base speeds at the end (and restarts nothing: both servers are stopped).
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
B=build/${1:-release}
"$B/graphion-server" --port 8080 > /tmp/s8_a.log 2>&1 & A=$!
"$B/graphion-server" --port 8081 > /tmp/s8_b.log 2>&1 & BB=$!
trap 'kill -TERM $A $BB 2>/dev/null || true; wait $A $BB 2>/dev/null || true' EXIT
for p in 8080 8081; do for _ in $(seq 1 100); do curl -fs localhost:$p/healthz > /dev/null && break; sleep 0.1; done; done

ROUTE='/v1/route?src=100&dst=9000'
before=$(curl -s "localhost:8081$ROUTE" | python3 -c 'import sys,json; d=json.load(sys.stdin); print(d["cost_ms"], d["epoch"])')
echo "B before: cost/epoch = $before"
path_edges=$(curl -s "localhost:8081$ROUTE" | python3 -c 'import sys,json; print(json.load(sys.stdin)["path"][:12])')
# Close every edge leaving the first 10 path nodes via a batch on A (edge ids found from the DB).
ids=$(docker exec -e MYSQL_PWD="$GRAPHION_DB_PASSWORD" graphion-mysql mysql -ugraphion graphion -N -e \
  "SELECT edge_id FROM edges WHERE src_node IN ($(echo "$path_edges" | tr -d '[] ')) LIMIT 30" | tr '\n' ' ')
body=$(python3 -c "import json,sys; print(json.dumps({'updates':[{'edge_id':int(i),'speed_kmph':5} for i in sys.argv[1:]]}))" $ids)
resp=$(curl -s -X POST -H 'Content-Type: application/json' -d "$body" localhost:8080/v1/edges:batch)
epoch=$(echo "$resp" | python3 -c 'import sys,json; d=json.load(sys.stdin); print(d["epoch"])')
echo "A batch: applied=$(echo "$resp" | python3 -c 'import sys,json; print(json.load(sys.stdin)["applied"])') epoch=$epoch"
after=$(curl -s "localhost:8081$ROUTE&min_epoch=$epoch" | python3 -c 'import sys,json; d=json.load(sys.stdin); print(d["cost_ms"], d["epoch"])')
echo "B after (min_epoch=$epoch): cost/epoch = $after"
single=$(curl -s -X POST -H 'Content-Type: application/json' -d '{"speed_kmph":30}' "localhost:8080/v1/edges/216?wait=1")
echo "A single (wait=1): $single"
echo "B /v1/graph: $(curl -s localhost:8081/v1/graph | python3 -c 'import sys,json; d=json.load(sys.stdin); print({k: d[k] for k in ("epoch","route_cache_epoch","tailer_last_poll_age_s")})')"
echo "B /readyz: $(curl -s localhost:8081/readyz)"
echo "future epoch: $(curl -s -o /dev/null -w '%{http_code}' "localhost:8081$ROUTE&min_epoch=$((epoch + 1000))")"
curl -s localhost:8081/metrics | grep -E '^graphion_(applied_epoch|changelog_gaps_total|changelog_rows_applied_total|tailer_lag_seconds_count)'
docker exec -e MYSQL_PWD="$GRAPHION_DB_PASSWORD" graphion-mysql mysql -ugraphion graphion \
  -e "UPDATE edges SET cur_speed_kmph = base_speed_kmph, closed = 0 WHERE cur_speed_kmph <> base_speed_kmph OR closed <> 0"
echo "speeds restored"
