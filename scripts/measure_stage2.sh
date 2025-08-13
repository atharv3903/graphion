#!/usr/bin/env bash
# Produces stage 2's numbers into evidence/. Requires the release preset built and MySQL up.
#
#   environment.md            machine/software
#   ingest_stats.json         pipeline counts, locality, timings (default options)
#   ingest_nocontract.json    same input without degree-2 contraction (to quantify contraction)
#   ingest_osmorder.json      same input numbered by OSM id instead of Hilbert (for comparison)
#   ingest_timing.txt         5 timed runs + determinism check (identical output hashes)
#   load.json                 MySQL bulk-load timings and verification
#   table_sizes.txt           on-disk size of v1 vs v2 tables
#   explain_*.txt             EXPLAIN ANALYZE of adjacency queries on v1 and v2 layouts
#   adjprobe.json             adjacency query latency, v1 vs v2, single node and 128-node block
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
B=build/release
OUT=evidence
mkdir -p "$OUT"
[ -x "$B/ingest" ] || { echo "build the release preset first" >&2; exit 1; }

echo "[1/7] environment"
bash scripts/env_info.sh > "$OUT/environment.md"
cat data/SOURCE.md >> "$OUT/environment.md"

echo "[2/7] ingest variants"
"$B/ingest" --in data/iitb.osm --out /tmp/g_nocontract --no-contract > "$OUT/ingest_nocontract.json"
"$B/ingest" --in data/iitb.osm --out /tmp/g_osmorder --osm-order > "$OUT/ingest_osmorder.json"

echo "[3/7] ingest timing + determinism (5 runs)"
: > "$OUT/ingest_timing.txt"
for i in 1 2 3 4 5; do
  rm -rf /tmp/g_run && /usr/bin/time -f "run $i: wall %e s, max RSS %M KB" "$B/ingest" --in data/iitb.osm --out /tmp/g_run \
    > /tmp/g_run_stats.json 2>> "$OUT/ingest_timing.txt"
  echo "run $i hashes: $(cd /tmp/g_run && sha256sum graph.bin nodes.tsv edges.tsv edges_v1.tsv | cut -c1-16 | tr '\n' ' ')" >> "$OUT/ingest_timing.txt"
done
grep -v '^graph:' "$OUT/ingest_timing.txt" > /tmp/t && mv /tmp/t "$OUT/ingest_timing.txt"
distinct=$(grep 'hashes' "$OUT/ingest_timing.txt" | cut -d: -f2 | sort -u | wc -l)
echo "distinct output hash sets across 5 runs: $distinct (1 = deterministic)" | tee -a "$OUT/ingest_timing.txt"

echo "[4/7] final ingest + MySQL load"
"$B/ingest" --in data/iitb.osm --out graph_out > "$OUT/ingest_stats.json"
"$B/load_graph" --dir graph_out --schema sql/schema_v2.sql --verify-samples 5000 | tee "$OUT/load.json"

SQL() { docker exec -e MYSQL_PWD="$GRAPHION_DB_PASSWORD" graphion-mysql mysql -ugraphion graphion "$@"; }

echo "[5/7] table sizes"
SQL -e "ANALYZE TABLE edges, edges_v1, nodes; SELECT table_name, table_rows, ROUND(data_length/1024) AS data_kb, ROUND(index_length/1024) AS index_kb FROM information_schema.tables WHERE table_schema='graphion' ORDER BY table_name;" \
  > "$OUT/table_sizes.txt"
cat "$OUT/table_sizes.txt"

echo "[6/7] EXPLAIN ANALYZE"
NODE=5000
OSM=$(SQL -N -e "SELECT osm_id FROM nodes WHERE node_id=$NODE")
LO=$(( (NODE / 128) * 128 )); HI=$(( LO + 127 ))
# GROUP_CONCAT silently truncates at group_concat_max_len (default 1024 chars); 128 OSM ids exceed it.
INLIST=$(SQL -N -e "SET SESSION group_concat_max_len = 1000000; SELECT GROUP_CONCAT(osm_id) FROM nodes WHERE node_id BETWEEN $LO AND $HI")
[ "$(echo "$INLIST" | tr ',' '\n' | wc -l)" -eq 128 ] || { echo "IN-list does not have 128 ids" >&2; exit 1; }
SQL -e "EXPLAIN ANALYZE SELECT dst_node, distance_m, speed_kmph, closed FROM edges_v1 WHERE src_node=$OSM" > "$OUT/explain_node_v1.txt"
SQL -e "EXPLAIN ANALYZE SELECT dst_node, edge_seq, length_m, cur_speed_kmph, closed FROM edges WHERE src_node=$NODE ORDER BY edge_seq" > "$OUT/explain_node_v2.txt"
SQL -e "EXPLAIN ANALYZE SELECT src_node, dst_node, length_m, cur_speed_kmph, closed FROM edges WHERE src_node BETWEEN $LO AND $HI ORDER BY src_node, edge_seq" > "$OUT/explain_block_v2.txt"
SQL -e "EXPLAIN ANALYZE SELECT src_node, dst_node, distance_m, speed_kmph, closed FROM edges_v1 WHERE src_node IN ($INLIST)" > "$OUT/explain_block_v1_in.txt"
for f in "$OUT"/explain_*.txt; do echo "--- $f"; sed 's/\\n/\n/g' "$f" | head -12; done

echo "[7/7] adjprobe"
taskset -c 0-7 "$B/adjprobe" --dir graph_out --iterations 5000 --block-iterations 1000 --warmup 1000 | tee "$OUT/adjprobe.json"
echo "done; raw outputs in $OUT/"
