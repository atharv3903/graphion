#!/usr/bin/env bash
# Prints the measurement environment as Markdown (saved with every set of numbers).
echo "## Environment"
echo
echo "- Date: $(date -Iseconds)"
echo "- Host: Windows 11 + WSL2 ($(uname -r))"
echo "- Distro: $(. /etc/os-release && echo "$PRETTY_NAME")"
echo "- CPU: $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | xargs) ($(nproc) logical CPUs visible to WSL)"
echo "- RAM visible to WSL: $(free -h | awk '/Mem:/ {print $2}')"
echo "- Compiler: $(g++ --version | head -1)"
echo "- MySQL server: $(docker exec graphion-mysql mysqld --version 2>/dev/null | sed 's/^.*Ver //' || echo unknown) (Docker Desktop, WSL2 backend)"
echo "- MySQL client library: $(pkg-config --modversion mysqlclient)"
echo "- Note: development numbers from WSL2 on a laptop; not a dedicated benchmark machine."
