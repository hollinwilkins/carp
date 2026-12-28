#!/usr/bin/env python3
"""Turn a board log's timestamped marker packets into cycles per operation.

usage: hb-bench-parse.py LOG HZ [PHASES_TSV]   (see hb-bench-run.sh)
"""
import re
import sys

log, hz = sys.argv[1], float(sys.argv[2])
names = {}
if len(sys.argv) > 3 and sys.argv[3]:
    for line in open(sys.argv[3]):
        if line.strip() and not line.startswith("#"):
            i, n = line.rstrip("\n").split("\t", 1)
            names[int(i)] = n
start, end, results = {}, {}, {}
passed = False
pat = re.compile(r"Errant request packet: ([0-9a-f]+) ([0-9a-f]+) t_ns=(\d+)")
for line in open(log):
    if "BSG PASS" in line:
        passed = True
    m = pat.search(line)
    if not m:
        continue
    epa, val, t = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3))
    if 0x1300 <= epa < 0x1380:
        start[(epa - 0x1300) // 4] = (t, val)
    elif 0x1380 <= epa < 0x1400:
        end[(epa - 0x1380) // 4] = (t, val)
    elif 0x1400 <= epa < 0x1800:
        results[(epa - 0x1400) // 4] = val
print(f"log: {log}")
print(f"{'phase':>5}  {'cycles/op':>10}  {'ops':>8}  name")
for p in sorted(start):
    if p not in end:
        print(f"{p:>5}  {'(no end)':>10}")
        continue
    (t0, n), (t1, _) = start[p], end[p]
    cyc = (t1 - t0) * 1e-9 * hz / max(n, 1)
    print(f"{p:>5}  {cyc:>10.2f}  {n:>8}  {names.get(p, '')}")
if results:
    print("results: " + ", ".join(f"{i}={v:#x}" for i, v in sorted(results.items())))
print("PASS" if passed else "NO PASS")
sys.exit(0 if passed else 1)
