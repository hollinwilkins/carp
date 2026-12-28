#!/usr/bin/env python3
"""Per-stage stack depth against the tile's 4 KB DMEM (M2-Q2, R10-Q2).

  carp-stack.py CALLGRAPH TILEDIR OBJDUMP_H

CALLGRAPH is the plugin's callgraph= output, TILEDIR holds GCC's *.su files
(-fstack-usage), OBJDUMP_H is `objdump -h` of the tile ELF. A stage's depth
is its own frame plus its deepest callee chain (device code has no
recursion: the plugin rejects it). Functions GCC inlined have no .su line and
count 0: their frames are in their callers'. The runtime's frames below a
step (main -> carp_device_main -> carp_worker -> try_step) come on top.
Functions run by carp_deep_call ("deep" lines) use their own stack: their
depth is reported, not counted in the caller's.
Exit status 1 when a stage leaves less than 256 bytes free.
"""
import glob, re, sys

graph, tiledir, objdump = sys.argv[1:4]
su = {}
for f in glob.glob(tiledir + "/*.su"):
    for line in open(f):
        m = re.match(r".*:(\S+)\t(\d+)\t", line)
        if m:
            name = m.group(1).split(".")[0]
            su[name] = max(su.get(name, 0), int(m.group(2)))
stages, calls, deep = [], {}, []
for line in open(graph):
    p = line.split()
    if p[0] == "stage": stages.append(p[1])
    elif p[0] == "call": calls.setdefault(p[1], []).append(p[2])
    elif p[0] == "deep" and p[2] not in deep: deep.append(p[2])
memo = {}
def depth(f):
    if f not in memo:
        memo[f] = su.get(f, 0) + max([depth(c) for c in calls.get(f, [])] or [0])
    return memo[f]
data_end = 0
for line in open(objdump):
    p = line.split()
    if len(p) >= 4 and p[1].endswith(".dmem"):
        data_end = max(data_end, int(p[3], 16) + int(p[2], 16))
base = sum(su.get(f, 0) for f in ("main", "carp_device_main", "carp_worker", "try_step"))
print(f"tile DMEM: data and bss end at {data_end} bytes; runtime frames {base} bytes")
bad = 0
for s in stages:
    free = 4096 - data_end - base - depth(s)
    flag = "  <-- under 256 bytes free" if free < 256 else ""
    bad |= free < 256
    print(f"  stage {s:24s} stack {depth(s):5d}  free {free:5d}{flag}")
for f in deep:   # on the stack its carp_deep_call gives it, not the tile's
    print(f"  deep  {f:24s} stack {depth(f):5d}  (carp_deep_call: needs this much of its stack)")
sys.exit(1 if bad else 0)
