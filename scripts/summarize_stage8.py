#!/usr/bin/env python3
"""Compact tables from stage 8's evidence."""
import json
import sys
from pathlib import Path

ev = Path(sys.argv[1] if len(sys.argv) > 1 else "evidence")


def load(p):
    p = ev / p
    return json.loads(p.read_text()) if p.exists() else None


print("--- E13a update throughput")
for t in (1, 8):
    for b in (1, 10, 100):
        r = load(f"e13a_t{t}_b{b}.json")
        if r:
            print(f"  writers={t} batch={b:>3}: {r['txns_per_s']:8.1f} txns/s {r['edges_per_s']:9.1f} edges/s "
                  f"p50={r['latency_ms']['p50']:7.2f} p99={r['latency_ms']['p99']:7.2f} ms epochs+={r['epochs_added']}")
print("--- E13b cross-process visibility (ms)")
for ti in (50, 10):
    r = load(f"e13b_tail{ti}.json")
    if r:
        print(f"  tail {ti:>2} ms: update p50={r['update_ms']['50']} | visible p50={r['visible_ms']['50']} p90={r['visible_ms']['90']} "
              f"p99={r['visible_ms']['99']} max={r['visible_ms']['max']} | ryw route p50={r['ryw_route_ms']['50']} "
              f"p99={r['ryw_route_ms']['99']} max={r['ryw_route_ms']['max']}")
    m = ev / f"e13b_tail{ti}_b_metrics.txt"
    if m.exists():
        print("   ", " ".join(l.strip() for l in m.read_text().splitlines() if "_sum" in l or "_count" in l or "gaps" in l))
print("--- E13c route-cache hit ratio under writes")
for u in ("0", "0.01", "0.05", "0.2"):
    rs = load(f"e13c_updates_{u}.json")
    if not rs:
        continue
    r = [x for x in rs if "mode" in x][0]
    rt, up = r["route"]["response_us"], r["update"]["response_us"]
    print(f"  updates={u:>5}: rc_hit={r['client_route_cache_hit_ratio']:.3f} route p50={rt['p50']/1000:.2f} p99={rt['p99']/1000:.2f} ms "
          f"| update n={up['count']} p50={up['p50']/1000:.2f} p99={up['p99']/1000:.2f} ms | err={r['errors']['total']} "
          f"server updates={r['server']['updates']:.0f}")
