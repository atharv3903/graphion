#!/usr/bin/env bash
# Stage 6, follow-up (added after E5b): at small capacities under 8 threads the sharded variants
# needed MORE DB queries than the global LRU (48 blocks: 649-792 vs 333). Separate the three
# differences — sampled promotion, per-shard LRU, coalescing — by switching sampled promotion off.
set -euo pipefail
cd "$(dirname "$0")/.."
source scripts/env.sh
B=build/release
OUT=evidence
SWEEP="taskset -c 0-7 $B/cache_sweep --verify 20 --dir graph_out --db-name graphion --granularity block --mode shared"
$SWEEP --impl sharded --shards 1 --no-sampled-promotion --no-coalesce --threads 8 --capacities 2048,6144 --warmup 50 \
  --routes 400 --seed 42 --out "$OUT/e5c_oneshard_exact_nocoalesce.json"
$SWEEP --impl sharded --shards 1 --no-sampled-promotion --threads 8 --capacities 2048,6144 --warmup 50 --routes 400 \
  --seed 42 --out "$OUT/e5c_oneshard_exact_coalesce.json"
$SWEEP --impl sharded --no-sampled-promotion --threads 8 --capacities 2048,6144 --warmup 50 --routes 400 --seed 42 \
  --out "$OUT/e5c_sharded16_exact_coalesce.json"
echo done
