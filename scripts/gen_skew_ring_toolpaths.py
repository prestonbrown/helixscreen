#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Regenerate the skew ring toolpaths in assets/skew_ring/.

A developer tool, run by hand when the ring model or the slicer settings change.
It renders tools/skew_ring/skew_ring.scad for each ring size and slices it
(toolpath_assets.py).

Needs openscad and an OrcaSlicer binary (--orca, or $ORCA_SLICER).
"""

import argparse
import subprocess
import tempfile
from pathlib import Path

from toolpath_assets import REPO, Part, add_orca_argument, write_toolpath

SOURCE = REPO / "tools" / "skew_ring"
OUTPUT = REPO / "assets" / "skew_ring"

RING_SIZES = (112, 92)
NOZZLES = ("0.4", "0.6")
# Across the flats the ring is SIZE; its stop tabs add 6 mm on each side.
TABS_MM = 12.0
# The ring's body ends here (skew_ring.scad); the letters, dots, posts and bars rise above it.
BODY_MM = 6.0


def render(size, out):
    subprocess.run(
        ["openscad", "-D", f"SIZE={size}", "-o", str(out), str(SOURCE / "skew_ring.scad")],
        check=True,
        capture_output=True,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    add_orca_argument(parser)
    parser.add_argument("--out", type=Path, default=OUTPUT)
    parser.add_argument("--wall-generator", default="classic", choices=("classic", "arachne"))
    args = parser.parse_args()

    with tempfile.TemporaryDirectory() as tmp:
        for size in RING_SIZES:
            stl = Path(tmp) / f"skew_ring_{size}.stl"
            render(size, stl)
            for nozzle in NOZZLES:
                part = Part("skew-ring", size, size + TABS_MM, nozzle, marks_above=BODY_MM,
                            settings={"wall_generator": args.wall_generator})
                write_toolpath(args.orca, stl, part, Path(tmp) / f"{size}_{nozzle}",
                               args.out / f"ring_{size}_n{nozzle.replace('.', '')}.gcode.gz")


if __name__ == "__main__":
    main()
