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
         ("m2", ["M2", "carp: graph API", "+ Clang plugin"], "ms", False),
         ("m3", ["M3", "koivg stages", "on carp"], "ms", False),
         ("m4", ["M4 (optional)", "hardware features,", "Cell-scale sim"], "later", True)]
for i, (k, lines, kind, dashed) in enumerate(steps):
    s.box(k, 20 + i * 250, 40, 210, 90, lines, kind=kind, dashed=dashed)
for a, b in [("m1", "m2"), ("m2", "m3"), ("m3", "m4")]:
    s.arrow(a, "r", b, "l")
s.text(20, 165, "Each milestone runs on the KV260 board, cross-checked in Verilator simulation.", size=12)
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
s.box("bp", 250, 485, 460, 55, ["BlackParrot (RV64)", "host for carp programs"], kind="tool")
s.box("dram", 800, 220, 180, 80, ["DRAM", "128 MB of board DDR"], kind="file")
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
