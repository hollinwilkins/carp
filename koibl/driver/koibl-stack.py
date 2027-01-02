#!/usr/bin/env python3
"""Per-stage stack depth, and the tile's 4 KB DMEM (M2-Q2, R10-Q2, milestone6.md).

  koibl-stack.py CALLGRAPH TILEDIR OBJDUMP_H [STACKS_C]

CALLGRAPH is the plugin's callgraph= output, TILEDIR holds GCC's *.su files
(-fstack-usage), OBJDUMP_H is `objdump -h` of the tile ELF, or - before the
link (koiblcc writes STACKS_C then, and reports DMEM after). A stage's depth
is its own frame plus its deepest callee chain (device code has no
recursion: the plugin rejects it). Functions GCC inlined have no .su line and
count 0: their frames are in their callers'.

A stage runs as a coroutine on a stack of its own, not the tile's: a stack
in DRAM, or the tiles' DMEM coroutine area when the build has one
(-DKOIBL_CORO_DMEM=BYTES, which koiblcc passes in the environment) and it
fits. Its need is its depth plus a margin for the runtime's frames under it.
STACKS_C gets koibl__kind_stack[], the needs by kind, linked into the tile
program; tile 0's setup gives each stage its mode and its stack in the run's
stack heap from it (milestone8.md 4.3). The tile's own stack holds only the
runtime (main -> koibl_device_main -> koibl_worker -> try_step ->
koibl__coro_step and the switch's frame).
Exit status 1 when the tile's stack has less than 256 bytes free.
"""
import glob, os, re, sys

graph, tiledir, objdump = sys.argv[1:4]
stacks_c = sys.argv[4] if len(sys.argv) > 4 else None
CORO_DMEM = int(os.environ.get("KOIBL_CORO_DMEM", "0").rstrip("uU"), 0)   # koibl.h's KOIBL_CORO_DMEM
# koibl's own frames under a stage: a wait that commits, parks and hands out
# turns (-DKOIBL_HWCTX), or koibl__coro_switch's. koiblcc checks the linked
# program against it (koibl-stack-check.py).
MARGIN = 384
MARGIN_HWCTX = 640
SWITCH_FRAME = 112
su = {}
for f in glob.glob(tiledir + "/*.su"):
    for line in open(f):
        m = re.match(r".*:(\S+)\t(\d+)\t", line)
        if m:
            name = m.group(1).split(".")[0]
            su[name] = max(su.get(name, 0), int(m.group(2)))
if "koibl__ctx_build" in su: MARGIN = MARGIN_HWCTX
stages, calls = [], {}
for line in open(graph):
    p = line.split()
    if p[0] == "stage": stages.append(p[1])
    elif p[0] == "call": calls.setdefault(p[1], []).append(p[2])
memo = {}
def depth(f):
    if f not in memo:
        memo[f] = su.get(f, 0) + max([depth(c) for c in calls.get(f, [])] or [0])
    return memo[f]
data_end = 0
for line in (open(objdump) if objdump != "-" else []):
    p = line.split()
    if len(p) >= 4 and p[1].endswith(".dmem"):
        data_end = max(data_end, int(p[3], 16) + int(p[2], 16))
base = sum(su.get(f, 0) for f in ("main", "koibl_device_main", "koibl_worker", "try_step", "koibl__coro_step")) + SWITCH_FRAME
free = 4096 - data_end - base
if objdump != "-": print(f"tile DMEM: data and bss end at {data_end} bytes; runtime frames {base} bytes; free {free}"
      + ("  <-- under 256 bytes free" if free < 256 else ""))
table = []
for s in stages:
    b = (depth(s) + MARGIN + 15) // 16 * 16
    table.append(b)
    where = "the DMEM coroutine area, saved when it waits" if b <= CORO_DMEM else "a stack in DRAM"
    print(f"  stage {s:24s} stack {depth(s):5d}  needs {b} bytes; runs on {where}")
if stacks_c:
    with open(stacks_c, "w") as f:
        f.write("/* koibl-stack.py: stages' stacks (depth plus margin), by kind */\n")
        f.write("#include <stdint.h>\n")
        f.write("const uint32_t koibl__kind_stack[] = { " + ", ".join(str(b) for b in table or [0]) + " };\n")
sys.exit(1 if objdump != "-" and free < 256 else 0)
