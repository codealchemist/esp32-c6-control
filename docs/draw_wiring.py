#!/usr/bin/env python3
"""Draws docs/images/wiring.svg: everything wired to the board's header.

The KY-040 encoder, the shortcut button and the 18650 cell with its slide
switch, on the back of the Waveshare ESP32-C6-Touch-LCD-1.47 (component
side, USB-C at the top). Header geometry from Waveshare's drawing, pins from
poc/src/pins.h. Usage (from docs/): python3 draw_wiring.py images
"""
import sys

OUT = sys.argv[1]
K = 9.0  # px per mm for the board

INK, MUTED, PCB = "#1f2328", "#59636e", "#2d333b"
WIRE = {
    "GND": "#24292f", "3V3": "#cf222e", "CLK": "#0969da", "DT": "#1a7f37",
    "SW": "#bf8700", "RXD": "#8250df", "VBAT": "#e16f24",
}

# Board geometry (mm), as in hardware/case/draw_specs.py.
W, H, R = 24.55, 44.50, 5.75
ROWS, PITCH, PIN1 = 17.78, 2.54, 9.85
HOLE_X, HOLE_Y = 3.77, 2.75
LEFT = ["VBUS", "GND", "TXD", "RXD", "RST", "1", "2", "3", "4", "5", "6"]
RIGHT = ["VBAT", "GND", "GND", "3V3", "SCL", "SDA", "13", "12", "9", "8", "7"]

BX, BY = 420, 120  # board's top-left corner
LX = BX + (W - ROWS) / 2 * K   # left row x
RX = BX + (W + ROWS) / 2 * K   # right row x


def pin_y(i):
    return BY + (PIN1 + i * PITCH) * K


out = []
add = out.append


def text(x, y, s, cls="", anchor="start", extra=""):
    add(f'<text class="{cls}" x="{x:.1f}" y="{y:.1f}" text-anchor="{anchor}" {extra}>{s}</text>')


def wire(color, pts, end_dot=True):
    d = " ".join(f"{x:.1f},{y:.1f}" for x, y in pts)
    add(f'<polyline points="{d}" fill="none" stroke="#ffffff" stroke-width="7" stroke-linejoin="round" stroke-linecap="round"/>')
    add(f'<polyline points="{d}" fill="none" stroke="{color}" stroke-width="3.5" stroke-linejoin="round" stroke-linecap="round"/>')
    if end_dot:
        x, y = pts[-1]
        add(f'<circle cx="{x:.1f}" cy="{y:.1f}" r="4.5" fill="{color}" stroke="#fff" stroke-width="1.5"/>')


# --- Board (drawn first, wires over it) --------------------------------------
add(f'<rect x="{BX}" y="{BY}" width="{W * K:.1f}" height="{H * K:.1f}" rx="{R * K:.1f}" fill="{PCB}"/>')
ux = BX + W * K / 2
add(f'<rect x="{ux - 4.5 * K:.1f}" y="{BY - 2:.1f}" width="{9 * K:.1f}" height="{3.4 * K:.1f}" rx="7" fill="#adb5bd"/>')
text(ux, BY + 3.4 * K + 16, "USB-C", "on", "middle")
for hx, hy in [(HOLE_X, HOLE_Y), (W - HOLE_X, HOLE_Y), (HOLE_X, H - HOLE_Y), (W - HOLE_X, H - HOLE_Y)]:
    add(f'<circle cx="{BX + hx * K:.1f}" cy="{BY + hy * K:.1f}" r="12" fill="#c9a227"/>')
    add(f'<circle cx="{BX + hx * K:.1f}" cy="{BY + hy * K:.1f}" r="7" fill="#fff"/>')
used = {("L", 1), ("L", 3), ("L", 7), ("L", 8), ("R", 0), ("R", 1), ("R", 2), ("R", 3), ("R", 10)}
for side, x, names in (("L", LX, LEFT), ("R", RX, RIGHT)):
    for i, name in enumerate(names):
        y = pin_y(i)
        on = (side, i) in used
        add(f'<rect x="{x - 7:.1f}" y="{y - 7:.1f}" width="14" height="14" rx="2" fill="{"#e6edf3" if on else "#768390"}"/>')
        add(f'<circle cx="{x:.1f}" cy="{y:.1f}" r="3.2" fill="{PCB}"/>')
        inside = side == "L"
        text(x + 13 if inside else x - 13, y + 4, name, "pin" + ("" if on else " dim"), "start" if inside else "end")
text(ux, BY + H * K - 56, "ESP32-C6-Touch-LCD-1.47", "on", "middle")
text(ux, BY + H * K - 41, "back (component side)", "on dim", "middle")

# --- KY-040 encoder (left), pins pointing down: GND + SW DT CLK -------------
EX, EY, EW, EH = 70, 150, 180, 92
add(f'<rect x="{EX}" y="{EY}" width="{EW}" height="{EH}" rx="6" fill="#1f6feb" opacity="0.92"/>')
add(f'<circle cx="{EX + 52}" cy="{EY + 46}" r="30" fill="#d0d7de"/>')
add(f'<circle cx="{EX + 52}" cy="{EY + 46}" r="13" fill="#8c959f"/>')
text(EX + 132, EY + 42, "KY-040", "on b", "middle")
text(EX + 132, EY + 60, "encoder", "on", "middle")
enc_pins = ["GND", "+", "SW", "DT", "CLK"]
px = {n: EX + 22 + i * 34 for i, n in enumerate(enc_pins)}
pin_bottom = EY + EH + 16
for n in enc_pins:
    add(f'<rect x="{px[n] - 2:.1f}" y="{EY + EH:.1f}" width="4" height="16" fill="#adb5bd"/>')
    text(px[n], EY + EH - 8, n, "on s", "middle")

# CLK -> left 3, SW -> left 4: down, then across to the left row.
wire(WIRE["CLK"], [(px["CLK"], pin_bottom), (px["CLK"], pin_y(7)), (LX, pin_y(7))])
wire(WIRE["SW"], [(px["SW"], pin_bottom), (px["SW"], pin_y(8)), (LX, pin_y(8))])
# DT, + and GND go to the right row: under the board and up its right side.
lanes = [("DT", "DT", 10, 560, RX + 70), ("+", "3V3", 3, 578, RX + 88), ("GND", "GND", 2, 596, RX + 106)]
for n, key, i, ly, lx in lanes:
    wire(WIRE[key], [(px[n], pin_bottom), (px[n], ly), (lx, ly), (lx, pin_y(i)), (RX, pin_y(i))])

# --- Shortcut button (between the encoder and the board) --------------------
SBX = 330
sy1, sy2 = pin_y(1), pin_y(3)
add(f'<rect x="{SBX - 16}" y="{(sy1 + sy2) / 2 - 16:.1f}" width="32" height="32" rx="4" fill="#57606a"/>')
add(f'<circle cx="{SBX}" cy="{(sy1 + sy2) / 2:.1f}" r="10" fill="#d0d7de"/>')
for yy in (sy1, sy2):
    add(f'<line x1="{SBX}" y1="{yy:.1f}" x2="{SBX}" y2="{(sy1 + sy2) / 2:.1f}" stroke="#adb5bd" stroke-width="3"/>')
wire(WIRE["GND"], [(SBX, sy1), (LX, sy1)])
wire(WIRE["RXD"], [(SBX, sy2), (LX, sy2)])
text(SBX - 26, (sy1 + sy2) / 2 - 4, "shortcut", "b", "end")
text(SBX - 26, (sy1 + sy2) / 2 + 12, "button", "b", "end")

# --- 18650 + slide switch (right) -------------------------------------------
CX, CY, CL, CD = 760, 300, 210, 56
add(f'<rect x="{CX}" y="{CY}" width="{CL}" height="{CD}" rx="9" fill="#2f6f4f"/>')
add(f'<rect x="{CX}" y="{CY}" width="22" height="{CD}" rx="9" fill="#24563d"/>')
add(f'<rect x="{CX + CL:.1f}" y="{CY + CD / 2 - 11:.1f}" width="6" height="22" rx="2" fill="#adb5bd"/>')
text(CX + 11, CY + CD / 2 + 7, "−", "on big", "middle")
text(CX + CL - 18, CY + CD / 2 + 7, "+", "on big", "middle")
text(CX + CL / 2, CY + CD / 2 + 5, "18650 (protected)", "on", "middle")
# Switch on the VBAT line.
SWX, vy = 690, pin_y(0)
add(f'<rect x="{SWX - 24}" y="{vy - 14:.1f}" width="48" height="28" rx="4" fill="#57606a"/>')
add(f'<rect x="{SWX - 4}" y="{vy - 22:.1f}" width="12" height="12" rx="2" fill="#d0d7de"/>')
text(SWX, vy - 30, "slide switch", "b", "middle")
wire(WIRE["VBAT"], [(SWX - 24, vy), (RX, vy)])
wire(WIRE["VBAT"], [(CX + CL + 6, CY + CD / 2), (CX + CL + 30, CY + CD / 2), (CX + CL + 30, vy), (SWX + 24, vy)], end_dot=False)
gy = pin_y(1)
wire(WIRE["GND"], [(CX, CY + CD / 2), (CX - 30, CY + CD / 2), (CX - 30, gy), (RX, gy)])

# --- Legend and notes ---------------------------------------------------------
LY = 650
items = [("GND", "GND"), ("3V3", "3V3 (encoder +)"), ("CLK", "CLK → GPIO3"), ("DT", "DT → GPIO7"),
         ("SW", "SW → GPIO4"), ("RXD", "shortcut → GPIO17"), ("VBAT", "battery + → VBAT")]
x = 40
for key, label in items:
    add(f'<line x1="{x}" y1="{LY}" x2="{x + 26}" y2="{LY}" stroke="{WIRE[key]}" stroke-width="4" stroke-linecap="round"/>')
    text(x + 34, LY + 4, label, "s2")
    x += 34 + 6.9 * len(label) + 22
text(40, LY + 34, "Encoder + goes to 3V3 only, never VBUS or VBAT. Battery + goes to VBAT only, never 3V3 or VBUS: check polarity first.", "warn")
text(40, LY + 54, "Pins 3 and 4 are the microSD card's lines: no card while the encoder is wired. The switch only cuts the battery; USB still powers the board.", "s2")
text(40, 52, "Panel wiring", "t")
text(40, 74, "Back of the board (component side), USB-C at the top. Greyed pins are free.", "s2")

WIDTH, HEIGHT = 1080, LY + 80
STYLE = f"""<style>
  text {{ font-family: -apple-system, 'Segoe UI', Helvetica, Arial, sans-serif; fill: {INK}; font-size: 13px; }}
  .t {{ font-size: 20px; font-weight: 700; }}
  .b {{ font-weight: 600; }}
  .s2 {{ fill: {MUTED}; }}
  .warn {{ fill: #cf222e; font-weight: 600; }}
  .on {{ fill: #ffffff; font-size: 12px; }}
  .on.b {{ font-size: 15px; font-weight: 700; }}
  .on.s {{ font-size: 11px; font-weight: 600; }}
  .on.big {{ font-size: 22px; font-weight: 700; }}
  .on.dim, .pin.dim {{ fill: #8b949e; }}
  .pin {{ fill: #ffffff; font-size: 10px; font-weight: 600; }}
</style>"""
svg = (f'<svg xmlns="http://www.w3.org/2000/svg" width="{WIDTH}" height="{HEIGHT}" viewBox="0 0 {WIDTH} {HEIGHT}">\n'
       f'{STYLE}\n<rect width="{WIDTH}" height="{HEIGHT}" fill="#ffffff"/>\n' + "\n".join(out) + "\n</svg>\n")
open(f"{OUT}/wiring.svg", "w").write(svg)
print("ok")
