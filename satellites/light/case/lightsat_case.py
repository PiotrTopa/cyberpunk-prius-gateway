"""Light satellite (RS485 id 106) case, new design in the seatwarmer style:
HW-039 heatsink out through the floor, M2 screws with captive nuts, one cable
gland, prints standing directly on the Photon Ultra plate.

Boards (positions/hole patterns taken from LightBox-Box_v2_main.stl, 2026-08-11):
  * HW-039 / BTS7960: holes 40 x 40, heatsink 32 x 50 (calipers 2026-11-25)
  * 4-channel relay module (HW-316): holes 68 x 48 (v2 print), outline ~75 x 55 (assumed)
  * 4x6 cm perfboard with the RP2040: holes 56 x 36 (calipers)
  * small unknown board: 2 holes 26 mm apart (v2 print), outline unknown -> reserved
    37 x 25 zone against the gland wall (v2: "up to the box wall")

Run:  ~/cad/.venv/bin/python ~/cad/parts/lightsat_case.py
Outputs: out/lightsat_base.{step,stl}, out/lightsat_lid.{step,stl}

Coordinates: X along the case (relay end at X=0 inside face), Y across (gland
wall at Y=IN_Y), Z up from the base bottom. Inner cavity starts at (0, 0, FLOOR).
"""
from pathlib import Path

from build123d import *

# ---------------------------------------------------------------- parameters
WALL = 2.5
FLOOR = 3.0
LID_T = 3.0           # longer lid than the seatwarmer: a little stiffer
IN_Y = 90.0           # widest that still prints standing with the lid beside it
IN_Z = 36.0           # relay modules + M25 locknut

# M2 hardware (resin clearances included)
M2_CLEAR = 2.4
M2_NUT_AF = 4.4
M2_NUT_H = 1.9

STANDOFF_D = 6.0
POST = 7.0            # square lid posts in the 4 corners
POST_NUT_DEPTH = 5.5
POST_HOLE_DEPTH = 11.0
GAP = 3.0             # between board outlines along X
END = 0.5             # board outline -> end wall (boards there are narrower than IN_Y - 2*POST)

# Boards: outline (x, y) along case X/Y, hole pattern (x, y), standoff height
RELAY = dict(size=(55.0, 75.0), holes=(48.0, 68.0), h=5.0)
HW = dict(size=(50.0, 50.0), holes=(40.0, 40.0), h=3.5)
PERF = dict(size=(40.0, 60.0), holes=(36.0, 56.0), h=7.0)
SMALL = dict(size=(37.0, 25.0), holes=(26.0, 0.0), h=5.0)   # outline is a reservation, holes from v2

HS_X, HS_Y = 50.0, 32.0   # heatsink long side along X (parallel to the terminal block, which faces +Y)
HS_CLEAR = 0.5
HW_Y0 = 2.0               # HW-039 PCB edge -> -Y wall

# M20x1.5 gland in the +Y wall, centred on the HW-039 section
GLAND_HOLE = 20.5
GLAND_LOCKNUT_R = 13.5
GLAND_Z = FLOOR + IN_Z / 2

MOUNT_HOLE = 4.5          # 4 floor holes for M4 (heatsink sticks out ~25 mm: use >= 28 mm spacers)

# ---------------------------------------------------------------- layout
x = END
RELAY["c"] = (x + RELAY["size"][0] / 2, IN_Y / 2); x += RELAY["size"][0] + GAP
HW["c"] = (x + HW["size"][0] / 2, HW_Y0 + HW["size"][1] / 2)
SMALL["c"] = (HW["c"][0], IN_Y - 10.0 - SMALL["size"][1] / 2)      # 10 mm left for the gland locknut
x += HW["size"][0] + GAP
PERF["c"] = (x + PERF["size"][0] / 2, IN_Y / 2); x += PERF["size"][0] + END
IN_X = x
OUT_X, OUT_Y = IN_X + 2 * WALL, IN_Y + 2 * WALL
BASE_Z = FLOOR + IN_Z
GLAND_X = HW["c"][0]


def holes(b):
    (cx, cy), (hx, hy) = b["c"], b["holes"]
    pts = {(cx + sx * hx / 2, cy + sy * hy / 2) for sx in (-1, 1) for sy in (-1, 1)}
    return sorted(pts)


def rect(b):
    (cx, cy), (sx, sy) = b["c"], b["size"]
    return (cx - sx / 2, cy - sy / 2, cx + sx / 2, cy + sy / 2)


POSTS = [(px, py) for px in (POST / 2, IN_X - POST / 2) for py in (POST / 2, IN_Y - POST / 2)]
MOUNTS = [(RELAY["c"][0], IN_Y / 2 + d) for d in (-20, 20)] + [(PERF["c"][0], IN_Y / 2 + d) for d in (-15, 15)]
BOARDS = dict(relay=RELAY, hw039=HW, perfboard=PERF, small=SMALL)


def nut_pocket_from_below(px, py, height):
    hole = Pos(px, py, 0) * Cylinder(M2_CLEAR / 2, height + 0.5, align=(Align.CENTER, Align.CENTER, Align.MIN))
    nut = Pos(px, py, 0) * extrude(RegularPolygon(M2_NUT_AF / 2, 6, major_radius=False), M2_NUT_H)
    return hole + nut


# ---------------------------------------------------------------- base
base = Pos(-WALL, -WALL, 0) * Box(OUT_X, OUT_Y, BASE_Z, align=(Align.MIN,) * 3)
base -= Pos(0, 0, FLOOR) * Box(IN_X, IN_Y, BASE_Z, align=(Align.MIN,) * 3)
for px, py in POSTS:
    base += Pos(px, py, FLOOR) * Box(POST, POST, IN_Z, align=(Align.CENTER, Align.CENTER, Align.MIN))

# heatsink window
base -= Pos(*HW["c"], 0) * Box(HS_X + 2 * HS_CLEAR, HS_Y + 2 * HS_CLEAR, FLOOR * 3,
                               align=(Align.CENTER, Align.CENTER, Align.CENTER))
# standoffs (HW-039 pads start inside the floor so they stand even beside the window)
for b in BOARDS.values():
    for px, py in holes(b):
        base += Pos(px, py, FLOOR / 2) * Cylinder(STANDOFF_D / 2, FLOOR / 2 + b["h"],
                                                  align=(Align.CENTER, Align.CENTER, Align.MIN))
for b in BOARDS.values():
    for px, py in holes(b):
        base -= nut_pocket_from_below(px, py, FLOOR + b["h"])

# lid posts: screw hole from the top + nut slot opening toward the cavity (along Y)
for px, py in POSTS:
    base -= Pos(px, py, BASE_Z - POST_HOLE_DEPTH) * Cylinder(
        M2_CLEAR / 2, POST_HOLE_DEPTH + 1, align=(Align.CENTER, Align.CENTER, Align.MIN))
    sy = 1 if py < IN_Y / 2 else -1
    zc = BASE_Z - POST_NUT_DEPTH
    nut = Pos(px, py, zc - M2_NUT_H / 2) * extrude(
        RegularPolygon(M2_NUT_AF / 2, 6, major_radius=False, rotation=30), M2_NUT_H)
    slot = Pos(px, py + sy * POST / 2, zc) * Box(M2_NUT_AF, POST, M2_NUT_H,
                                                 align=(Align.CENTER, Align.CENTER, Align.CENTER))
    base -= nut + slot

# gland hole in the +Y wall
base -= Pos(GLAND_X, IN_Y + WALL / 2, GLAND_Z) * Rot(90, 0, 0) * Cylinder(GLAND_HOLE / 2, WALL * 3)
# mounting holes through the floor
for px, py in MOUNTS:
    base -= Pos(px, py, 0) * Cylinder(MOUNT_HOLE / 2, FLOOR * 3)

# ---------------------------------------------------------------- lid
lid = Pos(-WALL, -WALL, 0) * Box(OUT_X, OUT_Y, LID_T, align=(Align.MIN,) * 3)
lip_in = 0.4
lip = Pos(lip_in, lip_in, -1.5) * Box(IN_X - 2 * lip_in, IN_Y - 2 * lip_in, 1.5, align=(Align.MIN,) * 3)
lip -= Pos(lip_in + 1.5, lip_in + 1.5, -2) * Box(IN_X - 2 * lip_in - 3, IN_Y - 2 * lip_in - 3, 3,
                                                 align=(Align.MIN,) * 3)
for px, py in POSTS:
    lip -= Pos(px, py, -2) * Box(POST + 1.0, POST + 1.0, 3, align=(Align.CENTER, Align.CENTER, Align.MIN))
lid += lip
for px, py in POSTS:
    lid -= Pos(px, py, -3) * Cylinder(M2_CLEAR / 2, 10, align=(Align.CENTER, Align.CENTER, Align.MIN))

# ---------------------------------------------------------------- checks
def overlap(a, b, gap=0.0):
    return a[0] < b[2] + gap and b[0] < a[2] + gap and a[1] < b[3] + gap and b[1] < a[3] + gap


problems = []
rects = {n: rect(b) for n, b in BOARDS.items()}
for n, r in rects.items():
    if r[0] < 0 or r[1] < 0 or r[2] > IN_X or r[3] > IN_Y:
        problems.append(f"{n} outside the cavity {r}")
    for px, py in POSTS:
        if overlap(r, (px - POST / 2, py - POST / 2, px + POST / 2, py + POST / 2)):
            problems.append(f"{n} hits lid post at ({px},{py})")
names = list(rects)
for i, a in enumerate(names):
    for b in names[i + 1:]:
        if overlap(rects[a], rects[b]):
            problems.append(f"{a} overlaps {b}")
for px, py in MOUNTS:
    for b in BOARDS.values():
        for hx, hy in holes(b):
            if (px - hx) ** 2 + (py - hy) ** 2 < (STANDOFF_D / 2 + 4.5) ** 2:
                problems.append(f"mount hole ({px},{py}) too close to a standoff ({hx},{hy})")
gl = (GLAND_X - GLAND_LOCKNUT_R, IN_Y - 6, GLAND_X + GLAND_LOCKNUT_R, IN_Y)
for n, r in rects.items():
    if overlap(r, gl):
        problems.append(f"gland locknut area hits {n}")
pad_gap_y = HW["holes"][1] / 2 - STANDOFF_D / 2 - (HS_Y / 2 + HS_CLEAR)

# ---------------------------------------------------------------- export
out = Path(__file__).resolve().parent.parent / "out"
out.mkdir(exist_ok=True)
for name, solid in (("lightsat_base", base), ("lightsat_lid", lid)):
    export_step(solid, str(out / f"{name}.step"))
    export_stl(solid, str(out / f"{name}.stl"), tolerance=0.01, angular_tolerance=0.1)
    bb = solid.bounding_box()
    print(f"{name}: valid={solid.is_valid} volume={solid.volume / 1000:.1f} cm3 "
          f"bbox={bb.size.X:.1f} x {bb.size.Y:.1f} x {bb.size.Z:.1f} mm")
print(f"inner {IN_X:.1f} x {IN_Y:.1f} x {IN_Z:.1f}, outer {OUT_X:.1f} x {OUT_Y:.1f} x {BASE_Z + LID_T:.1f}")
for n, b in BOARDS.items():
    r = rects[n]
    print(f"  {n:9s} outline x {r[0]:6.1f}..{r[2]:6.1f}  y {r[1]:5.1f}..{r[3]:5.1f}  holes {holes(b)}  standoff {b['h']} mm")
print(f"gland M20 centre x={GLAND_X:.1f} z={GLAND_Z:.1f}; locknut room above/below "
      f"{BASE_Z - GLAND_Z - GLAND_LOCKNUT_R:+.1f}/{GLAND_Z - FLOOR - GLAND_LOCKNUT_R:+.1f} mm")
print(f"HW-039 pad edge to window edge (Y): {pad_gap_y:+.1f} mm")
print("CHECKS:", "OK" if not problems else "\n  " + "\n  ".join(problems))
