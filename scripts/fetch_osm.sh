#!/usr/bin/env bash
# Download the IIT Bombay road extract from the public Overpass API into the shared data folder.
#   scripts/fetch_osm.sh [south west north east]
# Default box: 19.0734,72.8533 .. 19.1934,72.9733 (±0.06°: ~13.3 km N-S x 12.6 km E-W, centred on
# IIT Bombay main building 19.1334 N, 72.9133 E; covers Powai, Andheri E, Jogeshwari E, Ghatkopar,
# Vikhroli, Kanjurmarg, Bhandup). A first try at ±0.03° gave only 23,198 nodes; the larger box was chosen.
# Fetches every way tagged `highway` in the box plus all of its nodes (complete ways, so roads crossing
# the boundary are not cut mid-segment).
# The file is a fixed input for all stages: re-fetching changes the data (OSM is edited daily),
# so this runs once; SOURCE.md records exactly what was fetched and when.
set -euo pipefail
S=${1:-19.0734}; W=${2:-72.8533}; N=${3:-19.1934}; E=${4:-72.9733}
DATA="$(cd "$(dirname "$0")/.." && pwd)/data"
OUT="$DATA/iitb.osm"
mkdir -p "$DATA"
if [ -f "$OUT" ]; then echo "$OUT exists; delete it first to re-fetch"; exit 1; fi

QUERY="[out:xml][timeout:180];(way[\"highway\"]($S,$W,$N,$E););(._;>;);out body;"
echo "fetching bbox S=$S W=$W N=$N E=$E"
# Public Overpass instances are often overloaded (HTTP 429/502/504): retry with backoff, then mirrors.
ENDPOINT=""
for ep in https://overpass-api.de/api/interpreter \
          https://overpass.private.coffee/api/interpreter \
          https://maps.mail.ru/osm/tools/overpass/api/interpreter; do
  for attempt in 1 2 3; do
    if curl -sS --fail --max-time 300 -A "graphion-dev/0.2 (routing engine study project)" \
         --data-urlencode "data=$QUERY" "$ep" -o "$OUT.tmp"; then
      if grep -q '<osm' "$OUT.tmp" && ! grep -q '<remark>' "$OUT.tmp"; then ENDPOINT="$ep"; break 2; fi
      echo "  $ep returned a non-data response; retrying"
    fi
    echo "  attempt $attempt on $ep failed; waiting $((attempt * 15))s"
    sleep $((attempt * 15))
  done
done
[ -n "$ENDPOINT" ] || { echo "all Overpass endpoints failed" >&2; rm -f "$OUT.tmp"; exit 1; }
mv "$OUT.tmp" "$OUT"

{
  echo "# OSM source for Graphion"
  echo
  echo "- File: \`iitb.osm\` (OSM XML)"
  echo "- Source: Overpass API, $ENDPOINT"
  echo "- Fetched: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "- Bounding box (S,W,N,E): $S,$W,$N,$E"
  echo "- Query: \`$QUERY\`"
  echo "- Size: $(stat -c %s "$OUT") bytes"
  echo "- SHA-256: \`$(sha256sum "$OUT" | cut -d' ' -f1)\`"
  echo "- OSM data timestamp (osm_base): $(grep -o 'osm_base="[^"]*"' "$OUT" | head -1 | cut -d'"' -f2)"
  echo "- Licence: © OpenStreetMap contributors, Open Database License 1.0 (https://opendatacommons.org/licenses/odbl/1-0/)"
} > "$DATA/SOURCE.md"
cat "$DATA/SOURCE.md"
echo "nodes: $(grep -c '<node ' "$OUT")  ways: $(grep -c '<way ' "$OUT")"
