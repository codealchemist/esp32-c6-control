#!/usr/bin/env python3
"""Draws hardware/case/images/board-dimensions.svg and 18650-dimensions.svg.

Numbers come from Waveshare's dimension drawing for the
ESP32-C6-Touch-LCD-1.47 and from common 18650 sizes (see SPECS.md).
Usage: python3 draw_specs.py images   (from hardware/case)
"""
import sys

OUT = sys.argv[1]
K = 6.0  # px per mm

INK, MUTED, LINE, DIM = "#1f2328", "#59636e", "#8c959f", "#0969da"
PCB, GLASS, ACTIVE, METAL, HOLE = "#2d333b", "#16191d", "#3b5b7a", "#c9a227", "#ffffff"

STYLE = f"""<style>
  text {{ font-family: -apple-system, 'Segoe UI', Helvetica, Arial, sans-serif; fill: {INK}; }}
  .t {{ font-size: 15px; font-weight: 600; }}
  .s {{ font-size: 12px; fill: {MUTED}; }}
  .d {{ font-size: 12px; fill: {DIM}; font-weight: 600; }}
  .p {{ font-size: 8px; fill: #e6edf3; }}
  .dl {{ stroke: {DIM}; stroke-width: 1; fill: none; }}
  .ext {{ stroke: {LINE}; stroke-width: 0.75; stroke-dasharray: 3 2; fill: none; }}
</style>
<defs>
  <marker id="a" viewBox="0 0 8 8" refX="7.5" refY="4" markerWidth="7" markerHeight="7" orient="auto-start-reverse">
    <path d="M0,0.8 L8,4 L0,7.2 z" fill="{DIM}"/>
  </marker>
</defs>"""


def svg(w, h, body):
    return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}">\n'
            f'{STYLE}\n<rect width="{w}" height="{h}" fill="#ffffff"/>\n{body}\n</svg>\n')


def hdim(x1, x2, y, label, ext_from=None, above=True):
    """Horizontal dimension at y; extension lines from ext_from (a y) if given."""
    out = []
    if ext_from is not None:
        for x in (x1, x2):
            out.append(f'<line class="ext" x1="{x:.1f}" y1="{ext_from:.1f}" x2="{x:.1f}" y2="{y:.1f}"/>')
    out.append(f'<line class="dl" x1="{x1:.1f}" y1="{y:.1f}" x2="{x2:.1f}" y2="{y:.1f}" marker-start="url(#a)" marker-end="url(#a)"/>')
    ty = y - 5 if above else y + 14
    out.append(f'<text class="d" x="{(x1 + x2) / 2:.1f}" y="{ty:.1f}" text-anchor="middle">{label}</text>')
    return "\n".join(out)


def vdim(y1, y2, x, label, ext_from=None, left=True):
    out = []
    if ext_from is not None:
        for y in (y1, y2):
            out.append(f'<line class="ext" x1="{ext_from:.1f}" y1="{y:.1f}" x2="{x:.1f}" y2="{y:.1f}"/>')
    out.append(f'<line class="dl" x1="{x:.1f}" y1="{y1:.1f}" x2="{x:.1f}" y2="{y2:.1f}" marker-start="url(#a)" marker-end="url(#a)"/>')
    tx = x - 6 if left else x + 6
    anchor = "end" if left else "start"
    out.append(f'<text class="d" x="{tx:.1f}" y="{(y1 + y2) / 2 + 4:.1f}" text-anchor="{anchor}">{label}</text>')
    return "\n".join(out)


# --- Board -------------------------------------------------------------------
W, H, R = 24.55, 44.50, 5.75          # outline, corner radius
GW, GH = 22.05, 42.00                 # glass
AW, AH, A_TOP = 17.75, 32.93, 4.54    # active area, from the USB end
A_SIDE = 2.15                         # active area from the glass's long edge
DEPTH = 10.60                         # glass to standoff tips
HOLE_X, HOLE_Y, HOLE_D = 3.77, 2.75, 2.2   # M2 hole centres from edges
ROWS, PITCH, NPINS, PIN1 = 17.78, 2.54, 11, 9.85  # header
LEFT = ["VBUS", "GND", "TXD", "RXD", "RST", "1", "2", "3", "4", "5", "6"]
RIGHT = ["VBAT", "GND", "GND", "3V3", "SCL", "SDA", "13", "12", "9", "8", "7"]

b = []
top = 100

# Front view
fx = 90
b.append(f'<text class="t" x="{fx + W * K / 2:.1f}" y="30" text-anchor="middle">Front (screen)</text>')
b.append(f'<text class="s" x="{fx + W * K / 2:.1f}" y="47" text-anchor="middle">USB-C end at the top</text>')
b.append(f'<rect x="{fx}" y="{top}" width="{W * K:.1f}" height="{H * K:.1f}" rx="{R * K:.1f}" fill="{PCB}"/>')
gx, gy = fx + (W - GW) / 2 * K, top + (H - GH) / 2 * K
b.append(f'<rect x="{gx:.1f}" y="{gy:.1f}" width="{GW * K:.1f}" height="{GH * K:.1f}" rx="{(R - 1.25) * K:.1f}" fill="{GLASS}"/>')
ax, ay = gx + A_SIDE * K, top + A_TOP * K
b.append(f'<rect x="{ax:.1f}" y="{ay:.1f}" width="{AW * K:.1f}" height="{AH * K:.1f}" fill="{ACTIVE}"/>')
b.append(f'<text class="p" x="{ax + AW * K / 2:.1f}" y="{ay + AH * K / 2 - 4:.1f}" text-anchor="middle" style="font-size:11px">172 × 320</text>')
b.append(f'<text class="p" x="{ax + AW * K / 2:.1f}" y="{ay + AH * K / 2 + 10:.1f}" text-anchor="middle" style="font-size:11px">1.47" IPS</text>')
b.append(vdim(top, top + H * K, fx - 26, "44.50", ext_from=fx + 20))
b.append(hdim(fx, fx + W * K, top + H * K + 28, "24.55", ext_from=top + H * K - 20, above=False))
b.append(hdim(ax, ax + AW * K, top - 8, "17.75 active"))
b.append(vdim(ay, ay + AH * K, fx + W * K + 22, "32.93", ext_from=ax + AW * K, left=False))
b.append(vdim(top, ay, fx + W * K + 22, "4.54", left=False))
b.append(f'<text class="d" x="{fx - 4:.1f}" y="{top + H * K + 58:.1f}">R5.75 corners · glass 22.05 × 42.00</text>')

# Side view
sx = fx + W * K + 150
b.append(f'<text class="t" x="{sx + DEPTH * K / 2:.1f}" y="30" text-anchor="middle">Side</text>')
b.append(f'<text class="s" x="{sx + DEPTH * K / 2:.1f}" y="47" text-anchor="middle">glass on the left</text>')
body = 6.6  # module body (glass + PCB) before the standoffs, per the drawing
b.append(f'<rect x="{sx}" y="{top}" width="{body * K:.1f}" height="{H * K:.1f}" rx="6" fill="{PCB}"/>')
b.append(f'<rect x="{sx}" y="{top}" width="{1.6 * K:.1f}" height="{H * K:.1f}" rx="5" fill="{GLASS}"/>')
for yy in (HOLE_Y, H - HOLE_Y):
    cy = top + yy * K
    b.append(f'<rect x="{sx + body * K:.1f}" y="{cy - 1.6 * K:.1f}" width="{(DEPTH - body) * K:.1f}" height="{3.2 * K:.1f}" fill="{METAL}"/>')
b.append(hdim(sx, sx + DEPTH * K, top + H * K + 28, "10.60", ext_from=top + H * K - 20, above=False))
b.append(hdim(sx, sx + body * K, top - 8, "6.60"))
b.append(f'<text class="s" x="{sx + DEPTH * K + 8:.1f}" y="{top + HOLE_Y * K + 4:.1f}">M2 standoffs</text>')

# Back view
bx = sx + DEPTH * K + 170
b.append(f'<text class="t" x="{bx + W * K / 2:.1f}" y="30" text-anchor="middle">Back (components)</text>')
b.append(f'<text class="s" x="{bx + W * K / 2:.1f}" y="47" text-anchor="middle">22-pin header, 2.54 mm pitch</text>')
b.append(f'<rect x="{bx}" y="{top}" width="{W * K:.1f}" height="{H * K:.1f}" rx="{R * K:.1f}" fill="{PCB}"/>')
ux = bx + W * K / 2
b.append(f'<rect x="{ux - 4.5 * K:.1f}" y="{top - 1.5:.1f}" width="{9 * K:.1f}" height="{3.4 * K:.1f}" rx="6" fill="#adb5bd"/>')
b.append(f'<text class="s" x="{ux:.1f}" y="{top + 3.4 * K + 12:.1f}" text-anchor="middle" style="fill:#e6edf3">USB-C</text>')
holes = [(HOLE_X, HOLE_Y), (W - HOLE_X, HOLE_Y), (HOLE_X, H - HOLE_Y), (W - HOLE_X, H - HOLE_Y)]
for hx, hy in holes:
    b.append(f'<circle cx="{bx + hx * K:.1f}" cy="{top + hy * K:.1f}" r="{HOLE_D / 2 * K + 2:.1f}" fill="{METAL}"/>')
    b.append(f'<circle cx="{bx + hx * K:.1f}" cy="{top + hy * K:.1f}" r="{HOLE_D / 2 * K - 1:.1f}" fill="{HOLE}"/>')
row_x = [(W - ROWS) / 2, (W + ROWS) / 2]
for side, names in zip(row_x, (LEFT, RIGHT)):
    for i, name in enumerate(names):
        cx, cy = bx + side * K, top + (PIN1 + i * PITCH) * K
        b.append(f'<rect x="{cx - 5:.1f}" y="{cy - 5:.1f}" width="10" height="10" fill="#e6edf3" rx="1"/>')
        b.append(f'<circle cx="{cx:.1f}" cy="{cy:.1f}" r="2.4" fill="{PCB}"/>')
        inside = side < W / 2
        tx = cx + 9 if inside else cx - 9
        b.append(f'<text class="p" x="{tx:.1f}" y="{cy + 3:.1f}" text-anchor="{"start" if inside else "end"}">{name}</text>')
y_pins_end = top + (PIN1 + (NPINS - 1) * PITCH) * K
b.append(hdim(bx + row_x[0] * K, bx + row_x[1] * K, top + H * K + 28, "17.78 rows", ext_from=y_pins_end + 8, above=False))
b.append(hdim(bx + HOLE_X * K, bx + (W - HOLE_X) * K, top - 8, "17.00 holes"))
b.append(vdim(top + HOLE_Y * K, top + (H - HOLE_Y) * K, bx + W * K + 24, "39.00", ext_from=bx + (W - HOLE_X) * K, left=False))
b.append(vdim(top + PIN1 * K, y_pins_end, bx - 24, "25.40", ext_from=bx + row_x[0] * K - 6))
b.append(vdim(top, top + PIN1 * K, bx - 24, "9.85"))
b.append(f'<text class="d" x="{bx + W * K / 2:.1f}" y="{top + H * K + 58:.1f}" text-anchor="middle">M2 holes: 3.77 from the long edges,</text>')
b.append(f'<text class="d" x="{bx + W * K / 2:.1f}" y="{top + H * K + 74:.1f}" text-anchor="middle">2.75 from the ends</text>')

w = int(bx + W * K + 90)
h = int(top + H * K + 110)
b.append(f'<text class="s" x="{w - 12}" y="{h - 10}" text-anchor="end">Waveshare ESP32-C6-Touch-LCD-1.47 · mm · after Waveshare\'s drawing</text>')
open(f"{OUT}/board-dimensions.svg", "w").write(svg(w, h, "\n".join(b)))

# --- 18650 ------------------------------------------------------------------
K2 = 5.0
c = []
bare_l, prot_l, dia, case_l, case_d = 65.0, 69.0, 18.4, 70.0, 18.6
cx0, cy0 = 40, 100
L, D = prot_l * K2, dia * K2
c.append(f'<text class="t" x="{cx0}" y="30">Protected 18650 cell (side)</text>')
c.append(f'<text class="s" x="{cx0}" y="47">The protection board adds ~2–5 mm at the minus end</text>')
c.append(f'<rect x="{cx0}" y="{cy0}" width="{L:.1f}" height="{D:.1f}" rx="8" fill="#2f6f4f"/>')
# positive button
c.append(f'<rect x="{cx0 + L:.1f}" y="{cy0 + D / 2 - 2.5 * K2:.1f}" width="{0.8 * K2:.1f}" height="{5 * K2:.1f}" rx="2" fill="#adb5bd"/>')
c.append(f'<text x="{cx0 + L - 12:.1f}" y="{cy0 + D / 2 + 6:.1f}" text-anchor="end" style="fill:#fff;font-size:18px;font-weight:700">+</text>')
# protection board zone
pz = (prot_l - bare_l) * K2
c.append(f'<rect x="{cx0}" y="{cy0}" width="{pz:.1f}" height="{D:.1f}" rx="8" fill="#24563d"/>')
c.append(f'<text x="{cx0 + 8:.1f}" y="{cy0 + D / 2 + 6:.1f}" style="fill:#fff;font-size:18px;font-weight:700">−</text>')
c.append(hdim(cx0 + pz, cx0 + L, cy0 - 10, "≈65 bare cell"))
c.append(hdim(cx0, cx0 + L + 0.8 * K2, cy0 + D + 28, "67–70 protected, button top", ext_from=cy0 + D - 10, above=False))
c.append(vdim(cy0, cy0 + D, cx0 + L + 28, "Ø18.0–18.6", ext_from=cx0 + L, left=False))
# end view
ex = cx0 + L + 160
r = D / 2
c.append(f'<text class="t" x="{ex:.1f}" y="30" text-anchor="middle">End</text>')
c.append(f'<circle cx="{ex:.1f}" cy="{cy0 + r:.1f}" r="{r:.1f}" fill="#2f6f4f"/>')
c.append(f'<circle cx="{ex:.1f}" cy="{cy0 + r:.1f}" r="{2.5 * K2:.1f}" fill="#adb5bd"/>')
c.append(hdim(ex - r, ex + r, cy0 + D + 28, "Ø18", ext_from=cy0 + r, above=False))
w2, h2 = int(ex + r + 70), int(cy0 + D + 90)
c.append(f'<text class="s" x="{w2 - 12}" y="{h2 - 10}" text-anchor="end">mm · the case allows Ø{case_d} × {case_l:.0f} (batt_d, batt_len)</text>')
open(f"{OUT}/18650-dimensions.svg", "w").write(svg(w2, h2, "\n".join(c)))
print("ok")
