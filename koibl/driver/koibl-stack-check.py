#!/usr/bin/env python3
"""How deep koibl's own code goes under a stage, from a tile program.

  koibl-stack-check.py OBJDUMP KERNEL.RISCV

Follows the calls in the disassembly from every function a stage calls and
prints the deepest chain. koiblcc runs it after the link. The margin (koibl-stack.py, MARGIN) must be
larger: a stage whose stack is too small overwrites another's (bringup.md
B53). With -DKOIBL_HWCTX, also how deep the worker (context 0) goes, against
the room koibl.h leaves above the contexts' memory (KOIBL__CTX_MEM_HI). Exit
status 1 if something is too deep. Calls through pointers aren't followed,
but for the worker's to koibl__copy and cuda-lite's main to the kernel; the runtime makes none under a stage.
"""
import os, re, subprocess, sys

ROOTS = ("koibl__try_pop", "koibl__pop_wait", "koibl__emit_wait", "koibl_pop_any", "koibl_pop_n", "koibl_yield",
         "koibl_yield_on", "koibl_close", "koibl__group_k", "koibl__spmc_more", "koibl_out_wrote")
stack = os.path.join(os.path.dirname(os.path.abspath(__file__)), "koibl-stack.py")
text = subprocess.run([sys.argv[1], "-d", sys.argv[2]], capture_output=True, text=True, check=True).stdout
frame, calls, f = {}, {}, None
for l in text.splitlines():
    m = re.match(r"[0-9a-f]+ <(\S+)>:", l)
    if m: f = m[1]; frame[f] = 0; calls[f] = set(); continue
    if not f: continue
    m = re.search(r"addi\s+sp,sp,-(\d+)", l)
    if m: frame[f] += int(m[1])
    m = re.search(r"\b(?:jal|j|b\w+)\s.*<([^+>]+)>", l)
    if m and m[1] != f: calls[f].add(m[1])
memo = {}
def depth(x, above=()):
    if x in above or x not in frame: return 0, []
    if x not in memo:
        d, chain = max((depth(c, above + (x,)) for c in calls[x]), default=(0, []), key=lambda r: r[0])
        memo[x] = frame[x] + d, [f"{x} {frame[x]}"] + chain
    return memo[x]
deep, chain = max((depth(r) for r in ROOTS), key=lambda r: r[0])
hwctx = "koibl__ctx_build" in frame
margin = {m[1] or "MARGIN": int(m[2]) for m in re.finditer(r"^MARGIN(_HWCTX)? = (\d+)", open(stack).read(), re.M)}
m = margin["_HWCTX" if hwctx else "MARGIN"]
print(f"koibl under a stage: {deep} bytes of {m}: " + " > ".join(chain))
bad = deep > m
if hwctx:
    calls["koibl_worker"].add("koibl__copy")
    calls["main"].add("koibl_kernel")
    for x in ("main", "koibl_kernel"):               # setup's frame is gone before the contexts start
        if x in calls: calls[x] = {c for c in calls[x] if not c.startswith("setup")}
    memo.clear()
    deep, chain = depth("main")
    room = 576
    print(f"context 0: {deep} bytes of {room}: " + " > ".join(chain))
    bad |= deep > room
sys.exit(bad)
