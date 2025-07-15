#!/usr/bin/env bash
# Stop MySQL. Data is kept in the named volume; add --volumes to delete it.
set -euo pipefail
cd "$(dirname "$0")/.."
docker compose -f deploy/docker-compose.yml --env-file deploy/.env down "$@"
