#!/usr/bin/env bash
# Build the routable graph from data/iitb.osm and load it into MySQL.
#   scripts/build_graph.sh [preset]      (default: release)
# Outputs: graph_out/{graph.bin,nodes.tsv,edges.tsv,edges_v1.tsv,stats.json,load.json}
set -euo pipefail
cd "$(dirname "$0")/.."
P=${1:-release}
B="build/$P"
[ -x "$B/ingest" ] || { echo "build the $P preset first" >&2; exit 1; }
source scripts/env.sh
docker ps --filter name=graphion-mysql --format 'container: {{.Names}} {{.Status}}'
"$B/ingest" --in data/iitb.osm --out graph_out > /dev/null
echo "ingest: $(grep -o '"final":{[^}]*}' graph_out/stats.json)"
"$B/load_graph" --dir graph_out --schema sql/schema_v2.sql --verify-samples 3000 | tee graph_out/load.json
