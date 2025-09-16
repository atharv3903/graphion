#!/usr/bin/env python3
"""Print compact tables from stage 4's loadgen JSON files (evidence/*.json)."""
import json
import sys
from pathlib import Path

ev = Path(sys.argv[1] if len(sys.argv) > 1 else "evidence")


def runs(name):
    p = ev / name
    if not p.exists():
        return []
    return [r for r in json.loads(p.read_text()) if "mode" in r]


def row(r):
    rt = r["route"]["response_us"]
    sv = r["route"]["service_us"]
    s = r["server"]
    return (f'{r["mode"]:6} target={r["target_rate"]:>8} achieved={r["achieved_rate"]:>9.1f} n={rt["count"]:>7}  '
            f'p50={rt["p50"]/1000:>9.2f}ms p95={rt["p95"]/1000:>9.2f}ms p99={rt["p99"]/1000:>9.2f}ms '
            f'max={rt["max"]/1000:>9.1f}ms | svc p99={sv["p99"]/1000:>8.2f}ms | err={r["errors"]["total"]:>6} '
            f'5xx={r["errors"]["route_5xx"]:>5} | rc_hit={r["client_route_cache_hit_ratio"]:.3f} '
            f'db_q/1k={s["db_queries_per_1k_routes"]:>10.1f} upd={s["updates"]:.0f}')


for name in ["e1_zipf_cold.json", "e1_zipf_warm.json", "e1_zipf_warm2.json", "e3a_v1_uniform.json", "e3b_cached_w8.json",
             "e8_closed.json", "e8_open.json", "e3c_cached_w1.json", "slo_search_w1.json",
             "e3d_route_cache.json", "updates_0.json", "updates_0.001.json", "updates_0.01.json", "updates_0.05.json"]:
    rs = runs(name)
    if not rs:
        continue
    print(f"--- {name}")
    for r in rs:
        print("  " + row(r))
    for extra in json.loads((ev / name).read_text()):
        if "search_result" in extra:
            print("  search result:", extra["search_result"])
