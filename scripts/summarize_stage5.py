#!/usr/bin/env python3
"""Print compact tables from stage 5's evidence/*.json (cache_sweep rows and loadgen runs)."""
import json
import sys
from pathlib import Path

ev = Path(sys.argv[1] if len(sys.argv) > 1 else "evidence")


def load(name):
    p = ev / name
    return json.loads(p.read_text()) if p.exists() else []


for name in ["a1_node_shared.json", "a2_node_cold.json", "a3_block_shared_hilbert.json", "a4_block_cold_hilbert.json",
             "a5_block_shared_osm.json", "a6_block_cold_osm.json", "c1_block_shared_8threads.json", "c2_node_shared_8threads.json"]:
    rows = load(name)
    if not rows:
        continue
    print(f"--- {name}")
    for r in rows:
        q, ms, t = r["db_queries_per_route"], r["route_ms"], r["units_touched_per_route"]
        print(f'  {r["granularity"]:5} {r["mode"]:6} cap={r["capacity_nodes"]:>6} nodes ({r["entries"]:>5} entries, '
              f'{100 * r["capacity_frac_of_graph"]:5.1f}% of graph)  db_q/route mean={q["mean"]:>8.1f} p50={q["p50"]:>7.0f} '
              f'p99={q["p99"]:>7.0f} | touched={t["mean"]:>7.1f} refetch={r["refetch_total"]:>7.3f} '
              f'hit={r["adj_hit_ratio"]:.3f} | route p50={ms["p50"]:>8.2f} p99={ms["p99"]:>8.2f} ms')


def lg_row(r):
    rt, sv, s = r["route"]["response_us"], r["route"]["service_us"], r["server"]
    return (f'{r["mode"]:6} target={r["target_rate"]:>7} n={rt["count"]:>6} p50={rt["p50"]/1000:>9.2f} '
            f'p95={rt["p95"]/1000:>9.2f} p99={rt["p99"]/1000:>9.2f} ms | svc p99={sv["p99"]/1000:>8.2f} | '
            f'err={r["errors"]["total"]} rc_hit={r["client_route_cache_hit_ratio"]:.3f} '
            f'computed={s["routes_computed"]:.0f} db_q={s["db_adj_queries"]:.0f} db_q/1k={s["db_queries_per_1k_routes"]:.1f}')


for name in ["b1_e1_block_cold.json", "b1_e1_block_warm.json", "b1_e1_block_warm2.json", "b2_e3a_block2048.json",
             "b3_e3a_block16.json", "b3b_e3a_block16_v1steps.json"]:
    rows = [r for r in load(name) if "mode" in r]
    if not rows:
        continue
    print(f"--- {name}")
    for r in rows:
        print("  " + lg_row(r))
