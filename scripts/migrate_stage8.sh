#!/usr/bin/env bash
# Apply sql/migrate_stage8.sql to the given databases (default: graphion graphion_osm). Idempotent.
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
for db in "${@:-graphion graphion_osm}"; do
  for d in $db; do
    docker exec -i -e MYSQL_PWD="$GRAPHION_DB_PASSWORD" graphion-mysql mysql -ugraphion "$d" < sql/migrate_stage8.sql
    echo "migrated $d: epoch=$(docker exec -e MYSQL_PWD="$GRAPHION_DB_PASSWORD" graphion-mysql mysql -ugraphion "$d" -N -e "SELECT v FROM graph_meta WHERE k='epoch'")"
  done
done
