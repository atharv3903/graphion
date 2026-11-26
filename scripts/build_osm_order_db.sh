#!/usr/bin/env bash
# Stage 5 (E2b): build the SAME graph with node ids in OSM-id order (instead of Hilbert order) and
# load it into the separate database `graphion_osm`. The real graph in `graphion` is not touched.
#   scripts/build_osm_order_db.sh [preset]      (default: release)
# Outputs: graph_out_osm/{graph.bin, *.tsv, stats.json, load.json}
set -euo pipefail
cd "$(dirname "$0")/.."
P=${1:-release}
B="build/$P"
[ -x "$B/ingest" ] || { echo "build the $P preset first" >&2; exit 1; }
source scripts/env.sh

# The database exists on fresh containers (deploy/initdb/02_osm_order_database.sql); on an existing
# container (initdb ran before stage 5) create it once with the root account.
ROOT_PW=$(grep '^MYSQL_ROOT_PASSWORD=' deploy/.env | cut -d= -f2-)
docker exec -i -e MYSQL_PWD="$ROOT_PW" graphion-mysql mysql -uroot < deploy/initdb/02_osm_order_database.sql  # -i: pass stdin

"$B/ingest" --in data/iitb.osm --out graph_out_osm --osm-order > /dev/null
echo "ingest (OSM order): $(grep -o '"final":{[^}]*}' graph_out_osm/stats.json)"
"$B/load_graph" --dir graph_out_osm --schema sql/schema_v2.sql --database graphion_osm --verify-samples 3000 \
  | tee graph_out_osm/load.json
