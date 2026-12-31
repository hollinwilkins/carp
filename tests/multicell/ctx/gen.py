#!/usr/bin/env python3
# Random RV32IMAF programs for tests/multicell/ctx: SETS sets of 8.
#   prog_S_C(dram a0, local a1, dump a2, ctx a3)
# Each fills the registers, does LEN random operations (long ones left in
# flight, waits and lane operations between them), then stores x and f
# registers to dump. What a program leaves depends on it alone, so the dump
# must be the same run alone and among seven others.
import random, sys
seed, sets, length = int(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
rng = random.Random(seed)
X = [r for r in range(1, 32) if r not in (2, 3, 4, 10, 11, 12, 13)]   # sp gp tp a0-a3 stay
SAVE = [1, 8, 9] + list(range(18, 28)); FSAVE = [8, 9] + list(range(18, 28))
out = [".text"]
e = out.append
def x(): return f"x{rng.choice(X)}"
def f(): return f"f{rng.randrange(32)}"
lab = 0
def op(last=False):
    global lab
    k = rng.random()
    off = 4 * rng.randrange(1, 16); loc = 4 * rng.randrange(16)
    if k < .22: e(f" {rng.choice(['add','sub','xor','or','and','sltu','slt','sll','srl','sra'])} {x()},{x()},{x()}")
    elif k < .28: e(f" addi {x()},{x()},{rng.randrange(-2048,2048)}")
    elif k < .33: e(f" mul {x()},{x()},{x()}")
    elif k < .38: e(f" {rng.choice(['div','divu','rem','remu'])} {x()},{x()},{x()}")
    elif k < .45: e(f" lw {x()},{off}(a0)")
    elif k < .49: e(f" sw {x()},{off}(a0)")
    elif k < .52: e(f" lw {x()},{loc}(a1)")
    elif k < .55: e(f" sw {x()},{loc}(a1)")
    elif k < .58: e(f" {rng.choice(['amoadd.w','amoswap.w','amoor.w','amoadd.w.aq','amoswap.w.aq'])} {rng.choice([x(),x(),x(),'x0'])},{x()},(a0)")
    elif k < .62: e(f" flw {f()},{off}(a0)")
    elif k < .64: e(f" fsw {f()},{off}(a0)")
    elif k < .67: e(f" flw {f()},{loc}(a1)")
    elif k < .69: e(f" fsw {f()},{loc}(a1)")
    elif k < .75: e(f" {rng.choice(['fadd.s','fsub.s','fmul.s','fmin.s','fsgnjx.s'])} {f()},{f()},{f()}")
    elif k < .77: e(f" {rng.choice(['fmadd.s','fnmsub.s'])} {f()},{f()},{f()},{f()}")
    elif k < .79: e(f" {rng.choice(['fdiv.s '+f()+','+f(), 'fsqrt.s '+f()])},{f()}")
    elif k < .82: e(f" {rng.choice(['feq.s','flt.s','fle.s'])} {x()},{f()},{f()}")
    elif k < .84: e(f" fcvt.s.w {f()},{x()}")
    elif k < .86: e(f" fmv.w.x {f()},{x()}")
    elif k < .87: e(f" fmv.x.w {x()},{f()}")
    elif k < .90 and not last:
        lab += 1; e(f" {rng.choice(['beq','bne','blt','bgeu'])} {x()},{x()},.Lg{lab}")
        l = lab
        for _ in range(rng.randrange(1, 4)): op(True)
        e(f".Lg{l}:")
    elif k < .94: e(" csrw 0x7d0,x0")
    elif k < .97:   # a write just before the switch and a read of the same few registers just after
        h = lambda c, n: f"{c}{rng.choice([5, 6])}" if n else (f() if c == "f" else x())
        def edge(w, r):
            i = rng.randrange(5)
            if i == 0: e(f" fadd.s {h('f',w)},{h('f',r)},{h('f',r)}")
            elif i == 1: e(f" fmul.s {h('f',w)},{h('f',r)},{h('f',r)}")
            elif i == 2: e(f" flw {h('f',w)},{4*rng.randrange(16)}(a1)" if w else f" fsw {h('f',r)},{4*rng.randrange(16)}(a1)")
            elif i == 3: e(f" add {h('x',w)},{h('x',r)},{h('x',r)}")
            else: e(f" mul {h('x',w)},{h('x',r)},{h('x',r)}")
        for _ in range(rng.randrange(1, 3)): edge(1, 0)
        e(" csrw 0x7d0,x0")
        for _ in range(rng.randrange(1, 3)): edge(0, 1)
    else:   # put n in a lane of our own, wait for it, count it, take it
        l, n, r, r2 = rng.randrange(7), rng.randrange(1, 9), x(), x()
        e(f" li {r},{l << 16 | n}"); e(f" add {r},{r},a3"); e(f" csrw 0x7d6,{r}")
        e(f" li {r},{(1 << l) << rng.choice([0, 8])}"); e(f" csrw 0x7d0,{r}")
        e(f" csrr {r2},{0x7c0 + l}"); e(f" csrw {0x7c0 + l},{r2}")
for s in range(sets):
    for c in range(8):
        n = f"prog_{s}_{c}"
        e(f".align 4\n.global {n}\n{n}:")
        e(" addi sp,sp,-112")
        for i, r in enumerate(SAVE): e(f" sw x{r},{4*i}(sp)")
        for i, r in enumerate(FSAVE): e(f" fsw f{r},{52+4*i}(sp)")
        e(" csrw 0x7d0,x0")
        for r in X: e(f" li x{r},{rng.randrange(1 << 32) if rng.random() < .5 else rng.randrange(1000)}")
        for r in range(32):
            e(f" fcvt.s.w f{r},x{rng.choice(X)}") if rng.random() < .7 else e(f" fmv.w.x f{r},x{rng.choice(X)}")
        for _ in range(length): op()
        for i, r in enumerate(X): e(f" sw x{r},{4*i}(a2)")
        for r in range(32): e(f" fsw f{r},{4*(len(X)+r)}(a2)")
        for i, r in enumerate(SAVE): e(f" lw x{r},{4*i}(sp)")
        for i, r in enumerate(FSAVE): e(f" flw f{r},{52+4*i}(sp)")
        e(" addi sp,sp,112\n ret")
e(".section .dram,\"aw\"\n.align 2\n.global progs\nprogs:")
for s in range(sets):
    for c in range(8): e(f" .word prog_{s}_{c}")
print("\n".join(out))
