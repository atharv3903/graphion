#!/usr/bin/env bash
# Start MySQL in Docker and wait until it is healthy. Creates deploy/.env with random passwords once.
set -euo pipefail
cd "$(dirname "$0")/.."

if ! docker info >/dev/null 2>&1; then
  echo "Docker is not reachable. Start Docker and check your access with docker info." >&2
  exit 1
fi

if [ ! -f deploy/.env ]; then
  umask 077
  {
    echo "MYSQL_ROOT_PASSWORD=$(head -c 24 /dev/urandom | base64 | tr -dc 'A-Za-z0-9' | head -c 24)"
    echo "MYSQL_PASSWORD=$(head -c 24 /dev/urandom | base64 | tr -dc 'A-Za-z0-9' | head -c 24)"
  } > deploy/.env
  echo "created deploy/.env (local dev credentials, mode 600)"
fi

docker compose -f deploy/docker-compose.yml --env-file deploy/.env up -d
echo -n "waiting for MySQL to become healthy"
for _ in $(seq 1 90); do
  status=$(docker inspect -f '{{.State.Health.Status}}' graphion-mysql 2>/dev/null || echo starting)
  if [ "$status" = "healthy" ]; then echo " ok"; exit 0; fi
  echo -n "."
  sleep 2
done
echo " timed out" >&2
exit 1
