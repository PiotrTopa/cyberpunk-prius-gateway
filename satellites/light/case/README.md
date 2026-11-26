# Light satellite case (v3, 2026-11-26)

New design in the style of the seatwarmer satellite case; replaces the old
LightBox (v1 `stl/LightBox-box.stl`, removed; v2 sources stay in the FreeCAD
folder on the Windows side). Only the board positions/hole patterns were taken
from LightBox v2.

| File | Content |
|---|---|
| `lightsat_case.py` | build123d model (master copy in `~/cad/parts/`, run with `~/cad/.venv/bin/python`) |
| `lightsat_plate.py` | one print job: base + lid standing side by side |
| `lightsat_{base,lid}.{stl,step}`, `lightsat_plate.stl` | exported parts |
| `print_0.05_onplate.ini` | PrusaSlicer SLA profile: zero elevation (parts directly on the plate) |

## Boards

| Board | Holes | Standoff | Outline used |
|---|---|---|---|
| 4-ch relay module (HW-316) | 68 × 48 (from v2) | 5 mm | 75 × 55 **assumed** |
| HW-039 / BTS7960 | 40 × 40, heatsink window 33 × 51 | 3.5 mm | 50 × 50, terminal block toward the gland wall |
| 4×6 cm perfboard (RP2040) | 56 × 36 (calipers) | 7 mm | 60 × 40 |
| small board (unknown) | 2 holes 26 apart (from v2) | 5 mm | 37 × 25 zone reserved against the gland wall |

The model prints a clash check (boards vs lid posts, gland locknut, each other).

## Case

- 157 × 95 × 42 mm with lid; M2 screws with captive DIN 934 nuts (hex pockets
  under the floor, side slots in the 4 corner lid posts), lid with locating lip.
- One M20 cable gland (20.5 mm hole) in the long wall beside the HW-039.
- 4 × Ø4.5 floor holes for M4 mounting; the heatsink sticks out ~25 mm below, so
  mount on ≥ 28 mm spacers.

## Print (Anycubic Photon Ultra, Conjure Tough)

```bash
cd ~/cad && .venv/bin/python parts/lightsat_case.py && .venv/bin/python parts/lightsat_plate.py
SLICER_OPTS="--center 51.2,29.6" ./slice.sh out/lightsat_plate.stl 3.5 35 profiles/print_0.05_onplate.ini
```

157 mm tall, ~8.4 h, ~154 ml; supports only inside the box and in the gland hole.
Not printed yet (2026-11-26).
