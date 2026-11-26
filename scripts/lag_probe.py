#!/usr/bin/env python3
"""E13b: commit-to-visible latency across two server processes.

For each of N updates (one per `--gap` seconds): POST a speed change to server A (no wait), take the
epoch it returns, then poll server B's /v1/graph until B reports that epoch as applied. Records:
  visible_ms   time from sending the update to A until B has applied it (includes A's commit)
  ryw_ms       a GET /v1/route on B with min_epoch=<epoch> sent right after the update (read-your-writes)
Writes JSON with percentiles. Usage: lag_probe.py --a 8080 --b 8081 --n 200 --out file.json
"""
import argparse
import json
import random
import time
import urllib.request


def call(url, body=None):
    req = urllib.request.Request(url, data=None if body is None else json.dumps(body).encode(),
                                 headers={"Content-Type": "application/json"}, method="POST" if body is not None else "GET")
    with urllib.request.urlopen(req, timeout=10) as r:
        return json.loads(r.read())


def pct(v, p):
    v = sorted(v)
    if not v:
        return 0.0
    k = max(0, min(len(v) - 1, int(round(p / 100 * len(v) + 0.5)) - 1))
    return v[k]


ap = argparse.ArgumentParser()
ap.add_argument("--a", type=int, default=8080)
ap.add_argument("--b", type=int, default=8081)
ap.add_argument("--n", type=int, default=200)
ap.add_argument("--gap", type=float, default=0.1)
ap.add_argument("--edges", type=int, default=24662)
ap.add_argument("--nodes", type=int, default=11595)
ap.add_argument("--seed", type=int, default=5)
ap.add_argument("--label", default="")
ap.add_argument("--out", required=True)
a = ap.parse_args()
rng = random.Random(a.seed)
visible, ryw, update_ms = [], [], []
for i in range(a.n):
    edge = rng.randrange(a.edges)
    t0 = time.perf_counter()
    r = call(f"http://127.0.0.1:{a.a}/v1/edges/{edge}", {"speed_kmph": rng.randint(10, 60)})
    t1 = time.perf_counter()
    update_ms.append((t1 - t0) * 1000)
    epoch = r["epoch"]
    while call(f"http://127.0.0.1:{a.b}/v1/graph")["epoch"] < epoch:
        time.sleep(0.0005)
    visible.append((time.perf_counter() - t0) * 1000)
    # read-your-writes on B for the NEXT update: send the route right after the update returns
    edge = rng.randrange(a.edges)
    r = call(f"http://127.0.0.1:{a.a}/v1/edges/{edge}", {"speed_kmph": rng.randint(10, 60)})
    s, d = rng.randrange(a.nodes), rng.randrange(a.nodes)
    t2 = time.perf_counter()
    got = call(f"http://127.0.0.1:{a.b}/v1/route?src={s}&dst={d}&min_epoch={r['epoch']}")
    ryw.append((time.perf_counter() - t2) * 1000)
    assert got["epoch"] >= r["epoch"], "read-your-writes violated"
    time.sleep(a.gap)

out = {"label": a.label, "n": a.n,
       "update_ms": {p: round(pct(update_ms, p), 3) for p in (50, 90, 99)},
       "visible_ms": {p: round(pct(visible, p), 3) for p in (50, 90, 99)} | {"max": round(max(visible), 3)},
       "ryw_route_ms": {p: round(pct(ryw, p), 3) for p in (50, 90, 99)} | {"max": round(max(ryw), 3)}}
json.dump(out, open(a.out, "w"))
print(json.dumps(out))
