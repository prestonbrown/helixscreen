#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Regenerate the test cube toolpaths in assets/test_cube/.

A developer tool, run by hand when the cube model or the slicer settings change.
tools/test_cube/model.py draws the cube for each nozzle, so that every raised or
engraved line suits it; toolpath_assets.py slices it, and
tools/test_cube/thumbnail.py draws the picture for the print file. tools/test_cube/preview.py
draws the result at its real line widths: look at it before shipping a change.

Needs uv and an OrcaSlicer binary (--orca, or $ORCA_SLICER).
"""

import argparse
import os
import subprocess
import tempfile
from pathlib import Path

from toolpath_assets import REPO, Part, add_orca_argument, write_toolpath

MODEL = REPO / "tools" / "test_cube" / "model.py"
OUTPUT = REPO / "assets" / "test_cube"
SIZE_MM = 25

COMMON = {
    "wall_generator": "arachne",           # one clean line for each raised strand
    "min_feature_size": "85%",             # a thinner fin between two letters pokes out of the face
    "sparse_infill_density": "10%",
    "sparse_infill_pattern": "line",
    "resolution": "0.02",
    "ensure_vertical_shell_thickness": "none",
    "wall_loops": "2",
    "seam_position": "back",               # on the back right edge, never on the front left one
}
# The first layer and the layers above it end at exactly 25 mm.
NOZZLES = {
    "0.2": {"layer_height": "0.125", "initial_layer_print_height": "0.125", "wall_loops": "3",
            "top_shell_layers": "6", "bottom_shell_layers": "5"},
    "0.4": {"layer_height": "0.2", "initial_layer_print_height": "0.2"},
    "0.6": {"layer_height": "0.3", "initial_layer_print_height": "0.4"},
    "0.8": {"layer_height": "0.3", "initial_layer_print_height": "0.4"},
}


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    add_orca_argument(parser)
    parser.add_argument("--out", type=Path, default=OUTPUT)
    args = parser.parse_args()

    with tempfile.TemporaryDirectory() as tmp:
        for nozzle, settings in NOZZLES.items():
            stl = Path(tmp) / f"test_cube_{nozzle}.stl"
            subprocess.run(["uv", "run", "-q", str(MODEL), "--nozzle", nozzle, "--out", str(stl)], check=True)
            if nozzle == "0.4":
                thumbnail = args.out / "thumbnail.toolpath"
                args.out.mkdir(parents=True, exist_ok=True)
                # No display: the drawing must never open a window.
                env = {k: v for k, v in os.environ.items() if k not in ("DISPLAY", "WAYLAND_DISPLAY")}
                subprocess.run(["uv", "run", "-q", str(MODEL.with_name("thumbnail.py")), str(stl), str(thumbnail)],
                               check=True, env=env)
            part = Part("test-cube", SIZE_MM, SIZE_MM, nozzle, height=SIZE_MM, e_digits=4,
                        settings={**COMMON, **settings})
            write_toolpath(args.orca, stl, part, Path(tmp) / nozzle,
                           args.out / f"cube_n{nozzle.replace('.', '')}.toolpath")


if __name__ == "__main__":
    main()
