#!/usr/bin/env python3
"""Compact tables from stage 6's evidence (benchmark JSON, cache_sweep rows, loadgen runs)."""
import json
import sys
from pathlib import Path

ev = Path(sys.argv[1] if len(sys.argv) > 1 else "evidence")


def load(p):
    p = ev / p
    return json.loads(p.read_text()) if p.exists() else []


b = load("e4a_bench_adj_cache.json")
if b:
    print("--- E4a lookups (median of 3): million lookups/s across all threads")
    rows = {}
    for x in b["benchmarks"]:
        if x.get("aggregate_name") != "median":
            continue
        name, threads = x["run_name"].split("/")[0], int(x["run_name"].split("threads:")[1])
        rows.setdefault(name, {})[threads] = x["items_per_second"] / 1e6
    for name, r in rows.items():
        print(f"  {name:20} " + "  ".join(f"t{t}={v:7.1f}" for t, v in sorted(r.items())))

print("--- E4b whole graph cached: routes/s, p50, p99 (ms)")
for impl in ["global", "sharded_exact", "sharded", "oneshard"]:
    line = []
    for t in [1, 2, 4, 8]:
        r = load(f"e4b_{impl}_t{t}.json")
        if r:
            r = r[0]
            line.append(f"t{t}: {r['routes_per_s']:7.1f}/s p50={r['route_ms']['p50']:6.2f} p99={r['route_ms']['p99']:6.2f}")
    print(f"  {impl:14} " + " | ".join(line))

print("--- E5a cold start, 8 threads (ideal 91 block loads)")
for impl in ["global", "sharded_nocoalesce", "sharded"]:
    vals = []
    for s in [42, 43, 44]:
        r = load(f"e5a_{impl}_s{s}.json")
        if r:
            r = r[0]
            vals.append(f"loads={r['db_queries_total']} coalesced={r['coalesced_total']}")
    print(f"  {impl:20} " + " | ".join(vals))

print("--- E5b small caches, 8 threads")
for f in ["e5b_global", "e5b_oneshard_nocoalesce", "e5b_oneshard_coalesce", "e5b_sharded16_coalesce"]:
    for r in load(f + ".json"):
        print(f"  {f:26} cap={r['capacity_nodes']:>5} db_q/route={r['db_queries_per_route']['mean']:8.1f} "
              f"coalesced/route={r['coalesced_total'] / r['routes']:7.1f} refetch={r['refetch_total']:6.2f} "
              f"p50={r['route_ms']['p50']:8.2f} ms routes/s={r['routes_per_s']:6.1f}")


def lg(r):
    rt, sv = r["route"]["response_us"], r["route"]["service_us"]
    return (f'target={r["target_rate"]:>7} n={rt["count"]:>6} p50={rt["p50"]/1000:8.2f} p95={rt["p95"]/1000:8.2f} '
            f'p99={rt["p99"]/1000:8.2f} ms svc_p99={sv["p99"]/1000:8.2f} err={r["errors"]["total"]}')


for f in ["h_global_w8", "h_sharded_w8", "h_global_w8_slo", "h_sharded_w8_slo", "h_global_w1", "h_sharded_w1"]:
    rows = load(f + ".json")
    if not rows:
        continue
    print(f"--- {f}")
    for r in rows:
        print("  " + (lg(r) if "mode" in r else f"search result: {r['search_result']}"))
