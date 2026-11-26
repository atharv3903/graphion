#!/usr/bin/env python3
"""Compact tables from stage 7's evidence (benchmark JSON, cache_sweep rows, loadgen runs)."""
import json
import sys
from pathlib import Path

ev = Path(sys.argv[1] if len(sys.argv) > 1 else "evidence")


def load(p):
    p = ev / p
    return json.loads(p.read_text()) if p.exists() else []


b = load("e4ba_bench_adj_cache.json")
if b:
    print("--- E4b-a lookups (median of 3): million lookups/s across all threads | ns per lookup per thread")
    rows = {}
    for x in b["benchmarks"]:
        if x.get("aggregate_name") != "median":
            continue
        name, threads = x["run_name"].split("/")[0], int(x["run_name"].split("threads:")[1])
        rows.setdefault(name, {})[threads] = x["items_per_second"] / 1e6
    for name, r in rows.items():
        print(f"  {name:20} " + "  ".join(f"t{t}={v:7.1f}" for t, v in sorted(r.items())))

print("--- E4b-b whole graph cached: routes/s, p50, p99 (ms)")
for impl in ["global", "sharded", "qsbr"]:
    line = []
    for t in [1, 2, 4, 8]:
        r = load(f"e4bb_{impl}_t{t}.json")
        if r:
            r = r[0]
            line.append(f"t{t}: {r['routes_per_s']:7.1f}/s p50={r['route_ms']['p50']:6.2f} p99={r['route_ms']['p99']:6.2f}")
    print(f"  {impl:8} " + " | ".join(line))

print("--- E6a cold start qsbr, 8 threads (ideal 91)")
print("  " + " | ".join(f"loads={r[0]['db_queries_total']} coalesced={r[0]['coalesced_total']}"
                       for r in (load(f"e6a_qsbr_s{s}.json") for s in [42, 43, 44]) if r))

print("--- E6b small caches, 8 threads")
for f in ["e6b_global", "e6b_oneshard_exact_coalesce", "e6b_qsbr_nocoalesce", "e6b_qsbr"]:
    for r in load(f + ".json"):
        print(f"  {f:28} cap={r['capacity_nodes']:>5} db_q/route={r['db_queries_per_route']['mean']:8.1f} "
              f"refetch={r['refetch_total']:6.2f} p50={r['route_ms']['p50']:8.2f} ms routes/s={r['routes_per_s']:6.1f} "
              f"max_retired={r['qsbr_max_retired_bytes'] / 1e6:6.2f} MB freed={r['qsbr_freed']} bypass={r['qsbr_budget_bypasses']}")


def lg(r):
    rt, sv = r["route"]["response_us"], r["route"]["service_us"]
    return (f'target={r["target_rate"]:>8} n={rt["count"]:>6} p50={rt["p50"]/1000:8.2f} p95={rt["p95"]/1000:8.2f} '
            f'p99={rt["p99"]/1000:8.2f} ms svc_p99={sv["p99"]/1000:8.2f} err={r["errors"]["total"]}')


for f in ["h_sharded_w8", "h_qsbr_w8", "h_sharded_w8_slo", "h_qsbr_w8_slo", "h_global_w1", "h_qsbr_w1"]:
    rows = load(f + ".json")
    if not rows:
        continue
    print(f"--- {f}")
    for r in rows:
        print("  " + (lg(r) if "mode" in r else f"search result: {r['search_result']}"))
