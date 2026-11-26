#!/usr/bin/env bash
# Configure, build and test one or more presets.
#   scripts/build.sh                 -> debug
#   scripts/build.sh release tsan    -> each in turn
# Integration tests run only if GRAPHION_DB_PASSWORD is set (source scripts/env.sh), else they skip.
set -euo pipefail
cd "$(dirname "$0")/.."
: "${VCPKG_ROOT:?Set VCPKG_ROOT to your vcpkg checkout}"
presets=("$@")
[ ${#presets[@]} -eq 0 ] && presets=(debug)
for p in "${presets[@]}"; do
  echo "=== preset: $p ==="
  cmake --preset "$p"
  cmake --build --preset "$p" -j "$(nproc)"
  ctest --preset "$p" -j 4
done
