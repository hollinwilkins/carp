#!/usr/bin/env python3
"""Generates the plan's SVG diagrams and PNG previews. Run: python3 docs/planning/img/gen.py"""
import os

HERE = os.path.dirname(os.path.abspath(__file__))
FONT = "DejaVu Sans, Helvetica, Arial, sans-serif"
COL = {
    "tool": ("#e8f0fe", "#3b6fd8"),   # build-time tools
    "file": ("#f4f4f4", "#888888"),   # files / artifacts
    "rt": ("#e7f6ec", "#2e8b57"),     # runtime
    "ext": ("#fff4e0", "#d08a1a"),    # external (Dawn, browser, user)
    "ms": ("#eef0ff", "#5560c8"),     # milestone
    "later": ("#f6f6f6", "#9a9a9a"),
}


class Svg:
    def __init__(self, w, h):
        self.w, self.h, self.parts = w, h, []
        self.boxes = {}

    def box(self, key, x, y, w, h, lines, kind="tool", bold_first=True, dashed=False):
        fill, stroke = COL[kind]
        dash = ' stroke-dasharray="6 4"' if dashed else ""
        self.parts.append(
            f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="8" fill="{fill}" stroke="{stroke}" stroke-width="1.6"{dash}/>')
        n = len(lines)
        lh = 17
        y0 = y + h / 2 - (n - 1) * lh / 2 + 5
        for i, t in enumerate(lines):
            weight = "bold" if (i == 0 and bold_first) else "normal"
            size = 14 if i == 0 else 12
            color = "#1d1d1d" if i == 0 else "#444"
            self.parts.append(
                f'<text x="{x + w / 2}" y="{y0 + i * lh}" font-family="{FONT}" font-size="{size}" '
                f'font-weight="{weight}" fill="{color}" text-anchor="middle">{esc(t)}</text>')
        self.boxes[key] = (x, y, w, h)

    def anchor(self, key, side):
        x, y, w, h = self.boxes[key]
        return {"l": (x, y + h / 2), "r": (x + w, y + h / 2), "t": (x + w / 2, y), "b": (x + w / 2, y + h)}[side]

    def arrow(self, a, sa, b, sb, label=None, via=None, dashed=False, lx=0, ly=-6):
        p1, p2 = self.anchor(a, sa), self.anchor(b, sb)
        pts = [p1] + (via or []) + [p2]
        d = "M " + " L ".join(f"{px} {py}" for px, py in pts)
        dash = ' stroke-dasharray="5 4"' if dashed else ""
        self.parts.append(f'<path d="{d}" fill="none" stroke="#555" stroke-width="1.5" marker-end="url(#ah)"{dash}/>')
        if label:
            (ax, ay), (bx, by) = pts[-2], pts[-1]
            mx, my = (ax + bx) / 2 + lx, (ay + by) / 2 + ly
            self.parts.append(
                f'<text x="{mx}" y="{my}" font-family="{FONT}" font-size="11.5" fill="#333" text-anchor="middle">{esc(label)}</text>')

    def line(self, pts, label=None, dashed=False, lx=0, ly=-6):
        d = "M " + " L ".join(f"{px} {py}" for px, py in pts)
        dash = ' stroke-dasharray="5 4"' if dashed else ""
        self.parts.append(f'<path d="{d}" fill="none" stroke="#555" stroke-width="1.5" marker-end="url(#ah)"{dash}/>')
        if label:
            (ax, ay), (bx, by) = pts[-2], pts[-1]
            self.parts.append(
                f'<text x="{(ax + bx) / 2 + lx}" y="{(ay + by) / 2 + ly}" font-family="{FONT}" font-size="11.5" fill="#333" text-anchor="middle">{esc(label)}</text>')

    def text(self, x, y, t, size=12, anchor="start", color="#444", bold=False):
        w = "bold" if bold else "normal"
        self.parts.append(
            f'<text x="{x}" y="{y}" font-family="{FONT}" font-size="{size}" font-weight="{w}" fill="{color}" text-anchor="{anchor}">{esc(t)}</text>')

    def group(self, x, y, w, h, label):
        self.parts.append(
            f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="10" fill="none" stroke="#b5b5b5" stroke-width="1.2" stroke-dasharray="4 4"/>')
        self.text(x + 10, y + 18, label, size=12, color="#666", bold=True)

    def save(self, name):
        svg = (f'<svg xmlns="http://www.w3.org/2000/svg" width="{self.w}" height="{self.h}" viewBox="0 0 {self.w} {self.h}">\n'
               '<defs><marker id="ah" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" markerHeight="7" orient="auto-start-reverse">'
               '<path d="M 0 0 L 10 5 L 0 10 z" fill="#555"/></marker></defs>\n'
               f'<rect width="{self.w}" height="{self.h}" fill="#ffffff"/>\n' + "\n".join(self.parts) + "\n</svg>\n")
        with open(os.path.join(HERE, name), "w") as f:
            f.write(svg)


def esc(t):
    return t.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")



def link(s, pts):
    """A plain connection with no arrowhead (a mesh link)."""
    d = "M " + " L ".join(f"{px} {py}" for px, py in pts)
    s.parts.append(f'<path d="{d}" fill="none" stroke="#777" stroke-width="2.2"/>')


# ---------------------------------------------------------------- overview: milestones
s = Svg(1000, 190)
steps = [("m1", ["M1", "Runtime in C", "+ microbenchmarks"], "ms", False),
         ("m2", ["M2", "koibl: graph API", "+ Clang plugin"], "ms", False),
         ("m3", ["M3", "koivg stages", "on koibl"], "ms", False),
         ("m4", ["M4", "one koibl graph", "across cells (sim)"], "ms", False),
         ("m5", ["M5", "koivg's draw step", "as a pipeline"], "ms", False)]
for i, (k, lines, kind, dashed) in enumerate(steps):
    s.box(k, 20 + i * 196, 40, 172, 90, lines, kind=kind, dashed=dashed)
for a, b in [("m1", "m2"), ("m2", "m3"), ("m3", "m4"), ("m4", "m5")]:
    s.arrow(a, "r", b, "l")
s.text(20, 165, "M1–M3 and M5 run on the KV260 board, cross-checked in Verilator; M4 (and M5 P4) in a multi-cell Verilator simulation.", size=12)
s.save("overview-milestones.svg")

# ---------------------------------------------------------------- overview: the machine
s = Svg(1000, 600)
s.group(200, 15, 560, 535, "FPGA (PL), 20 MHz manycore")
s.box("arm", 20, 220, 150, 80, ["ARM (PS)", "Linux, runs", "programs"], kind="ext")
s.box("v0", 250, 70, 200, 50, ["vcache", "8 KB"], kind="file")
s.box("v1", 510, 70, 200, 50, ["vcache", "8 KB"], kind="file")
s.box("t00", 250, 155, 200, 95, ["Tile (0,0)", "4 KB memory", "4 KB I-cache"], kind="rt")
s.box("t10", 510, 155, 200, 95, ["Tile (1,0)", "4 KB memory", "4 KB I-cache"], kind="rt")
s.box("t01", 250, 285, 200, 95, ["Tile (0,1)", "4 KB memory", "4 KB I-cache"], kind="rt")
s.box("t11", 510, 285, 200, 95, ["Tile (1,1)", "4 KB memory", "4 KB I-cache"], kind="rt")
s.box("v2", 250, 415, 200, 50, ["vcache", "8 KB"], kind="file")
s.box("v3", 510, 415, 200, 50, ["vcache", "8 KB"], kind="file")
s.box("bp", 250, 485, 460, 55, ["BlackParrot (RV64)", "host for koibl programs"], kind="tool")
s.box("dram", 800, 220, 180, 80, ["DRAM", "512 MB of board DDR"], kind="file")
for a, b in [("v0", "t00"), ("v1", "t10"), ("t00", "t01"), ("t10", "t11"), ("t01", "v2"), ("t11", "v3")]:
    link(s, [s.anchor(a, "b"), s.anchor(b, "t")])
for a, b in [("t00", "t10"), ("t01", "t11")]:
    link(s, [s.anchor(a, "r"), s.anchor(b, "l")])
link(s, [s.anchor("v2", "b"), (350, 485)])
link(s, [s.anchor("v3", "b"), (610, 485)])
s.arrow("arm", "r", "t00", "l", label="packets", via=[(215, 260), (215, 202)])
# every vcache reaches DRAM: the north row over the top, the south row around the bottom
link(s, [s.anchor("v1", "t"), (610, 50)])
s.line([s.anchor("v0", "t"), (350, 50), (890, 50), (890, 220)])
link(s, [s.anchor("v3", "r"), (890, 440)])
s.line([s.anchor("v2", "l"), (232, 440), (232, 570), (890, 570), (890, 300)])
s.save("overview-machine.svg")

# ---------------------------------------------------------------- M1: the worker loop
s = Svg(1000, 470)
s.group(20, 15, 960, 120, "A pipeline graph")
s.box("a", 50, 55, 140, 60, ["Stage A"], kind="rt")
s.box("qab", 240, 62, 130, 46, ["queue", "bounded"], kind="file", bold_first=False)
s.box("b", 420, 55, 140, 60, ["Stage B"], kind="rt")
s.box("qbc", 610, 62, 130, 46, ["queue", "bounded"], kind="file", bold_first=False)
s.box("c", 790, 55, 140, 60, ["Stage C"], kind="rt")
for x, y in [("a", "qab"), ("qab", "b"), ("b", "qbc"), ("qbc", "c")]:
    s.arrow(x, "r", y, "l")
s.group(20, 170, 960, 280, "Every tile runs the same worker loop")
s.box("pick", 50, 215, 190, 70, ["1. Pick", "a runnable stage"], kind="tool")
s.box("res", 285, 215, 190, 70, ["2. Reserve", "output space"], kind="tool")
s.box("step", 520, 215, 190, 70, ["3. step(State)", "never waits"], kind="tool")
s.box("commit", 755, 215, 190, 70, ["4. Commit", "output, save State"], kind="tool")
s.arrow("pick", "r", "res", "l")
s.arrow("res", "r", "step", "l")
s.arrow("step", "r", "commit", "l")
s.arrow("commit", "b", "pick", "b", via=[(850, 320), (145, 320)])
s.box("table", 285, 355, 425, 70, ["Stage table (DRAM)", "each stage's State, bounds and queues"], kind="file")
s.line([s.anchor("table", "l"), (100, 390), (100, 285)], dashed=True)
s.save("m1-worker-loop.svg")

# ---------------------------------------------------------------- M2: one file to two programs, and a run
s = Svg(1000, 580)
s.group(20, 15, 960, 300, "Build: koiblcc g1.c")
s.box("src", 40, 70, 150, 60, ["g1.c", "one source"], kind="file")
s.box("plug", 240, 70, 190, 60, ["Clang plugin", "koibl-plugin.so"], kind="tool")
s.box("dev", 480, 45, 210, 50, ["g1.koibl.dev.c", "tile source"], kind="file")
s.box("host", 480, 125, 210, 50, ["g1.koibl.host.c", "stage table"], kind="file")
s.box("tcc", 740, 45, 220, 50, ["manycore GCC", "tile ELF"], kind="tool")
s.box("bcc", 740, 215, 220, 60, ["riscv64 GCC", "BlackParrot ELF"], kind="tool")
s.arrow("src", "r", "plug", "l")
s.arrow("plug", "r", "dev", "l", via=[(455, 100), (455, 70)])
s.arrow("plug", "r", "host", "l", via=[(455, 100), (455, 150)])
s.arrow("dev", "r", "tcc", "l")
s.line([s.anchor("host", "r"), (790, 150), (790, 215)])
s.arrow("src", "b", "bcc", "l", label="unchanged", via=[(115, 245)], lx=-150)
s.line([(910, 95), (910, 215)])
s.text(918, 160, "mailbox", size=11.5, color="#333")
s.text(918, 175, "address", size=11.5, color="#333")
s.group(20, 340, 960, 225, "Run")
s.box("bp", 40, 420, 220, 70, ["BlackParrot", "builds and runs the graph"], kind="tool")
s.box("desc", 380, 420, 240, 70, ["Graph descriptor", "States, queues (DRAM)"], kind="file")
s.box("tiles", 740, 420, 220, 70, ["Tiles 0..3", "descriptor to worker loop"], kind="rt")
s.arrow("bp", "r", "desc", "l", label="vcache window")
s.arrow("desc", "r", "tiles", "l", label="read")
s.line([s.anchor("bp", "t"), (150, 385), (850, 385), s.anchor("tiles", "t")])
s.text(500, 378, "mailbox: go", size=11.5, anchor="middle", color="#333")
s.line([s.anchor("tiles", "b"), (850, 530), (150, 530), s.anchor("bp", "b")])
s.text(500, 548, "tile 0 mailbox: done (polled)", size=11.5, anchor="middle", color="#333")
s.save("m2-flow.svg")

# ---------------------------------------------------------------- M3: koivg on koibl
s = Svg(1000, 510)
s.group(20, 15, 290, 300, "x86, build time: kvg-scene")
s.box("gen", 40, 55, 250, 55, ["Scene generator", "koivg API calls"], kind="tool")
s.box("cpu", 40, 140, 250, 55, ["koivg CPU backend", "reference PNG"], kind="ext")
s.box("exp", 40, 225, 250, 70, ["Export", "batches + tag scans,", "draw table, row CRCs"], kind="file")
s.arrow("gen", "b", "cpu", "t")
s.line([(70, 110), (70, 225)])
s.group(330, 15, 650, 300, "Tiles: the koibl graph")
s.box("d0", 350, 60, 150, 55, ["draw 0", "flatten, tile, sort, strips"], kind="rt")
s.box("d1", 350, 200, 150, 55, ["draw D-1", "every D-th path"], kind="rt")
s.text(425, 165, "…", size=18, anchor="middle")
s.box("f0", 800, 60, 160, 55, ["fine 0", "rows r mod F = 0"], kind="rt")
s.box("f1", 800, 200, 160, 55, ["fine F-1", "merge in draw order"], kind="rt")
s.text(880, 165, "…", size=18, anchor="middle")
s.arrow("d0", "r", "f0", "l", label="q[0][0]: strips by row")
s.line([(500, 95), (800, 220)])
s.line([(500, 220), (800, 95)])
s.arrow("d1", "r", "f1", "l", label="q[D-1][F-1]", ly=18)
s.text(560, 290, "D × F queues; a marker ends each draw", size=11.5, anchor="middle", color="#333")
s.group(20, 340, 960, 155, "BlackParrot (host)")
s.box("load", 40, 400, 210, 70, ["Load scene", "koibl_buffer_new, koibl_write"], kind="tool")
s.box("run", 300, 400, 200, 70, ["koibl_run", "streaming or bulk"], kind="tool")
s.box("check", 550, 400, 190, 70, ["Read RGBA8", "row CRCs vs reference"], kind="tool")
s.box("png", 790, 400, 170, 70, ["PNG", "hex on the console"], kind="file")
s.arrow("load", "r", "run", "l")
s.arrow("run", "r", "check", "l")
s.arrow("check", "r", "png", "l")
s.line([s.anchor("exp", "b"), (165, 400)], label="scene.h", lx=35, ly=30)
s.line([(400, 400), (425, 255)], dashed=True)
s.line([(880, 255), (645, 400)], dashed=True)
s.text(785, 330, "fine encodes its rows", size=11.5, anchor="start", color="#333")
s.save("m3-graph.svg")

# ---------------------------------------------------------------- M4: one koibl graph over several cells
s = Svg(1000, 470)
s.group(20, 15, 960, 75, "x86 host (bsg_replicant, cuda-lite over DPI)")
s.box("hb", 40, 35, 420, 45, ["koibl/host/hb: koibl_graph, koibl_place(stage, cell)"], kind="tool")
s.box("launch", 500, 35, 460, 45, ["one descriptor per cell; all cells launched together"], kind="tool")
s.arrow("hb", "r", "launch", "l")
for i, (x, name, lines) in enumerate([(20, "cell 0", ["draw 0 … draw D-1", "scene in cell 0 DRAM"]),
                                     (510, "cell 1", ["fine 0 … fine F-1", "target rows in cell 1 DRAM"])]):
    s.group(x, 120, 470, 230, f"{name}: 4×2 tiles, its own vcaches and DRAM")
    s.box(f"st{i}", x + 30, 160, 410, 60, ["koibl worker on every tile"] + lines[:1], kind="rt")
    s.box(f"mem{i}", x + 30, 260, 410, 60, ["cell DRAM", lines[1] + "; in-cell queues"], kind="file")
    s.arrow(f"st{i}", "b", f"mem{i}", "t")
s.box("ring", 560, 380, 360, 70, ["bridge queue", "a koibl_mpmc in a cell-1 tile's DMEM,", "at a global address"], kind="ext")
s.line([(255, 220), (255, 415), (560, 415)], label="remote stores (bsg_global_pod_ptr)", lx=-20, ly=-8)
s.line([(740, 380), (740, 220)], label="local pops", lx=40, ly=0)
s.line([(735, 80), (735, 120)], dashed=True)
s.line([(255, 80), (255, 120)], dashed=True)
s.save("m4-cells.svg")

# ---------------------------------------------------------------- M5: koivg's draw step split
s = Svg(1000, 330)
s.group(20, 15, 300, 300, "geom[G]: every G-th path")
s.box("fl", 40, 60, 260, 70, ["flatten (koivg, unchanged)", "on the DRAM stack; koibl_yield", "when the line window fills"], kind="rt")
s.box("tw", 40, 190, 260, 70, ["tile walk", "a window's lines to tiles,", "binned by row band"], kind="rt")
s.arrow("fl", "b", "tw", "t", label="≤ L lines")
s.group(560, 15, 420, 300, "band[F]: tile rows r mod F = b")
s.box("col", 580, 50, 380, 55, ["collect draw d's tiles", "ordered merge by owner(d)"], kind="rt")
s.box("srt", 580, 125, 380, 55, ["sort, cells, strips", "koivg's kvg__cpu_draw_strips"], kind="rt")
s.box("bl", 580, 200, 380, 45, ["blend into the band's rows"], kind="rt")
s.box("enc", 580, 260, 380, 40, ["encode RGBA8"], kind="rt")
s.arrow("col", "b", "srt", "t")
s.arrow("srt", "b", "bl", "t")
s.arrow("bl", "b", "enc", "t")
s.line([(300, 225), (430, 225), (430, 78), (580, 78)], label="tile records (6 words), G × F queues", lx=-60, ly=-10)
s.save("m5-split.svg")
