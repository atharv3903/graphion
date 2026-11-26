# Source this file:  source scripts/env.sh
# Exports the GRAPHION_DB_* variables used by the server, tools and integration tests.
_here="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [ ! -f "$_here/deploy/.env" ]; then
  echo "deploy/.env missing: run scripts/db_up.sh first" >&2
  return 1 2>/dev/null || exit 1
fi
export GRAPHION_DB_HOST=127.0.0.1
export GRAPHION_DB_PORT=3307
export GRAPHION_DB_USER=graphion
export GRAPHION_DB_NAME=graphion
export GRAPHION_DB_PASSWORD="$(grep '^MYSQL_PASSWORD=' "$_here/deploy/.env" | cut -d= -f2-)"
unset _here
