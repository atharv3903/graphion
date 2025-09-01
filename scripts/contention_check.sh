#!/usr/bin/env bash
# Is warm (DB-free) routing slowed by the single adjacency-cache mutex?
# Same pairs, cache large enough for the whole graph, 1 vs 2 vs 4 vs 8 threads.
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
for T in 1 2 4 8; do
  taskset -c 0-7 build/release/route_bench --dir graph_out --pairs 400 --threads "$T" --adj-entries 16384 --verify 0 \
    > "evidence/contention_t$T.json"
  echo "threads=$T warm_new: $(grep -oE '"phase":"warm_new"[^]]*' evidence/contention_t$T.json | grep -oE '"routes_per_s":[0-9.]*|"p50":[0-9.]*|"p99":[0-9.]*' | head -3 | paste -sd' ')"
done
