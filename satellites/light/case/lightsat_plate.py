"""One print job: light satellite base + lid standing side by side on the plate.

Base stands on its perfboard end wall (relay end up; the M25 gland is in a long wall);
the lid stands on its short edge next to it.
Run after lightsat_case.py:  ~/cad/.venv/bin/python ~/cad/parts/lightsat_plate.py
"""
from pathlib import Path

from build123d import *

GAP = 2.0   # between base and lid on the plate

out = Path(__file__).resolve().parent.parent / "out"
base = import_step(str(out / "lightsat_base.step"))
lid = import_step(str(out / "lightsat_lid.step"))


def stand(solid, flip):
    """Long axis (X) vertical; flip=True puts the X-min end (gland wall) on top."""
    s = solid.rotate(Axis.Y, 90 if flip else -90)
    bb = s.bounding_box()
    return s.translate((-bb.min.X, -bb.min.Y, -bb.min.Z))


b = stand(base, flip=True)          # base: original Z (height 35) is now X, Y stays 90
l = stand(lid, flip=True)
# lay both thin dimensions along plate Y: rotate about Z so the 90/70 mm sides run along X
b = b.rotate(Axis.Z, 90); bb = b.bounding_box(); b = b.translate((-bb.min.X, -bb.min.Y, -bb.min.Z))
l = l.rotate(Axis.Z, 90); lb = l.bounding_box(); l = l.translate((-lb.min.X, -lb.min.Y, -lb.min.Z))
bb, lb = b.bounding_box(), l.bounding_box()
l = l.translate(((bb.size.X - lb.size.X) / 2, bb.size.Y + GAP, 0))

plate = Compound([b, l])
export_stl(plate, str(out / "lightsat_plate.stl"), tolerance=0.01, angular_tolerance=0.1)
pb = plate.bounding_box()
print(f"base {bb.size.X:.1f} x {bb.size.Y:.1f} x {bb.size.Z:.1f}, lid {lb.size.X:.1f} x {lb.size.Y:.1f} x {lb.size.Z:.1f}")
print(f"plate {pb.size.X:.1f} x {pb.size.Y:.1f} x {pb.size.Z:.1f} mm (limit 102.4 x 57.6 x 165)")
