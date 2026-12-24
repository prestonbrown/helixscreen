#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Regenerate the skew ring toolpaths in assets/skew_ring/.

A developer tool, run by hand when the ring model or the slicer settings change.
It renders tools/skew_ring/skew_ring.scad for each ring size, slices it with
OrcaSlicer using the flattened profiles beside it, and keeps the bare toolpath:
moves and fan, X/Y centered on 0,0. The app adds the printer's own start, end,
temperatures and flow limit.

Needs openscad and an OrcaSlicer binary (--orca, or $ORCA_SLICER).
"""

import argparse
import gzip
import io
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SOURCE = REPO / "tools" / "skew_ring"
OUTPUT = REPO / "assets" / "skew_ring"

RING_SIZES = (112, 92)
NOZZLES = ("0.4", "0.6")
# Across the flats the ring is SIZE; its stop tabs add 6 mm on each side.
TABS_MM = 12.0
FILAMENT_DIAMETER_MM = 1.75
# The ring's body ends here (skew_ring.scad); the letters, dots, posts and bars rise above it.
BODY_MM = 6.0
# The app changes filament at this line when the markings get their own color.
MARKS_LINE = "; marks"
# Extruded line centers sit inside the model's outline by about half a line.
EXTENT_TOLERANCE_MM = 0.3
CENTER_TOLERANCE_MM = 0.05

WORD = re.compile(r"([XYZEF])(-?\d*\.?\d+)")


def fail(message):
    sys.exit(f"gen_skew_ring_toolpaths: {message}")


def number(value):
    text = f"{value:.3f}".rstrip("0").rstrip(".")
    return "0" if text == "-0" else text


def render(size, out):
    subprocess.run(
        ["openscad", "-D", f"SIZE={size}", "-o", str(out), str(SOURCE / "skew_ring.scad")],
        check=True,
        capture_output=True,
    )


def slice_model(orca, stl, nozzle, work, wall_generator):
    process = work / f"p{nozzle}.json"
    text = (SOURCE / f"p{nozzle}.json").read_text()
    text = re.sub(r'\n "wall_generator": "\w+",', "", text)
    text = text.replace("{", '{\n "wall_generator": "%s",' % wall_generator, 1)
    process.write_text(text)

    out = work / "out"
    out.mkdir()
    # No display and no session bus: Orca must never open a window.
    env = {k: v for k, v in os.environ.items()
           if k not in ("DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS")}
    result = subprocess.run(
        [orca, "--slice", "0", "--arrange", "1", "--orient", "0",
         "--datadir", str(work / "data"),
         "--load-settings", f"{SOURCE / f'm{nozzle}.json'};{process}",
         "--load-filaments", str(SOURCE / f"f{nozzle}.json"),
         "--outputdir", str(out), str(stl)],
        env=env, capture_output=True, text=True, timeout=300,
    )
    gcode = out / "plate_1.gcode"
    if result.returncode != 0 or not gcode.exists():
        fail(f"OrcaSlicer failed for {stl.name}:\n{result.stdout}\n{result.stderr}")
    return gcode.read_text()


def setting(gcode, name):
    found = re.search(rf"^; {name} = (.*)$", gcode, re.MULTILINE)
    if not found:
        fail(f"the sliced file does not state {name}")
    return found.group(1).strip()


def estimated_seconds(gcode):
    text = setting(gcode, r"estimated printing time \(normal mode\)")
    units = {"d": 86400, "h": 3600, "m": 60, "s": 1}
    return sum(int(n) * units[u] for n, u in re.findall(r"(\d+)([dhms])", text))


def toolpath(gcode):
    """The moves and fan commands of the executable block, as (command, words)."""
    block = re.search(
        r"^; EXECUTABLE_BLOCK_START$(.*?)^; EXECUTABLE_BLOCK_END$", gcode, re.M | re.S
    )
    if not block:
        fail("no executable block")
    layer = float(setting(gcode, "layer_height"))
    moves = []
    relative_e = False
    marked = False
    for raw in block.group(1).splitlines():
        top = re.match(r";Z:([\d.]+)$", raw)
        # A layer belongs to the body or the markings by its middle, as it was sliced.
        if top and not marked and float(top.group(1)) - layer / 2 > BODY_MM:
            marked = True
            moves.append((MARKS_LINE, None))
        code = raw.split(";", 1)[0].strip()
        if not code:
            continue
        command = code.split()[0]
        if command in ("G0", "G1"):
            if not relative_e:
                fail("a move before M83")
            words = dict(WORD.findall(code))
            if len(words) != len(code.split()) - 1:
                fail(f"a move with words this tool does not know: {code}")
            moves.append((command, {k: float(v) for k, v in words.items()}))
        elif command in ("M106", "M107"):
            moves.append((code, None))
        elif command == "M83":
            relative_e = True
        elif command not in ("G90", "G21", "M73", "M140"):
            fail(f"unexpected command: {code}")
    if not marked:
        fail("no layer above the ring's body")
    return moves


def extent(moves):
    """Bounding box of the extruded segments."""
    xs, ys = [], []
    x = y = None
    for _, words in moves:
        if words is None:
            continue
        nx, ny = words.get("X", x), words.get("Y", y)
        if words.get("E", 0) > 0 and ("X" in words or "Y" in words):
            if x is None or y is None:
                fail("extrusion from an unknown position")
            xs += [x, nx]
            ys += [y, ny]
        x, y = nx, ny
    return min(xs), max(xs), min(ys), max(ys)


def build(gcode, size, nozzle):
    """The asset's text for one sliced file, checked."""
    for name, wanted in (("use_relative_e_distances", "1"), ("brim_type", "no_brim"),
                         ("skirt_loops", "0"), ("filament_shrink", "100%"),
                         ("enable_arc_fitting", "disabled")):
        if setting(gcode, name) != wanted:
            fail(f"{name} is {setting(gcode, name)}, not {wanted}")

    moves = toolpath(gcode)
    x0, x1, y0, y1 = extent(moves)
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    for _, words in moves:
        if words is None:
            continue
        for axis, center in (("X", cx), ("Y", cy)):
            if axis in words:
                words[axis] = round(words[axis] - center, 3)

    x0, x1, y0, y1 = extent(moves)
    line_width = float(setting(gcode, "line_width"))
    for span in (x1 - x0, y1 - y0):
        if abs(span + line_width - (size + TABS_MM)) > EXTENT_TOLERANCE_MM:
            fail(f"ring {size}: extent {span:.3f} does not match {size + TABS_MM:.0f} mm")
    if max(abs(x0 + x1), abs(y0 + y1)) / 2 > CENTER_TOLERANCE_MM:
        fail(f"ring {size}: not centered")

    heights = sorted({float(z) for z in re.findall(r"^;Z:([\d.]+)$", gcode, re.M)})
    lines = [
        f"; helix-skew-ring size={size} nozzle={nozzle}"
        f" first_layer={setting(gcode, 'initial_layer_print_height')}"
        f" layer={setting(gcode, 'layer_height')} line_width={number(line_width)}"
        f" height={number(heights[-1])} layers={len(heights)}"
        f" seconds={estimated_seconds(gcode)}"
        f" filament_mm={number(sum(max(0.0, w.get('E', 0.0)) for _, w in moves if w and ('X' in w or 'Y' in w)))}"
    ]
    for command, words in moves:
        if words is None:
            lines.append(command)
        else:
            lines.append(" ".join(
                [command] + [f"{a}{number(v) if a != 'E' else e_number(v)}" for a, v in words.items()]
            ))
    return "\n".join(lines) + "\n"


def e_number(value):
    return f"{value:.5f}".rstrip("0").rstrip(".")


def deterministic_gzip(text):
    buffer = io.BytesIO()
    with gzip.GzipFile(filename="", mode="wb", fileobj=buffer, compresslevel=9, mtime=0) as out:
        out.write(text.encode("ascii"))
    return buffer.getvalue()


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--orca", default=os.environ.get("ORCA_SLICER", "orca-slicer"))
    parser.add_argument("--out", type=Path, default=OUTPUT)
    parser.add_argument("--wall-generator", default="classic", choices=("classic", "arachne"))
    args = parser.parse_args()

    args.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        for size in RING_SIZES:
            stl = Path(tmp) / f"skew_ring_{size}.stl"
            render(size, stl)
            for nozzle in NOZZLES:
                work = Path(tmp) / f"{size}_{nozzle}"
                work.mkdir()
                gcode = slice_model(args.orca, stl, nozzle, work, args.wall_generator)
                if setting(gcode, "wall_generator") != args.wall_generator:
                    fail("the slicer ignored the wall generator")
                data = deterministic_gzip(build(gcode, size, nozzle))
                name = f"ring_{size}_n{nozzle.replace('.', '')}.gcode.gz"
                (args.out / name).write_bytes(data)
                print(f"{name}: {len(data)} bytes, {estimated_seconds(gcode)} s")


if __name__ == "__main__":
    main()
