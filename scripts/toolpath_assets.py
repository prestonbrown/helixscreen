# SPDX-License-Identifier: GPL-3.0-or-later
"""Slices a shipped test print and writes its bare toolpath, for gen_*_toolpaths.py.

A toolpath is moves and fan only, X/Y centered on 0,0, under one header line the app
reads (toolpath_print.h). The app adds the printer's own start, end, temperatures and
flow limit. The slicer is OrcaSlicer with the flattened profiles in tools/print_profiles/.
"""

import gzip
import json
import os
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
PROFILES = REPO / "tools" / "print_profiles"

# Extruded line centers sit inside the model's outline by about half a line.
EXTENT_TOLERANCE_MM = 0.3
CENTER_TOLERANCE_MM = 0.05

WORD = re.compile(r"([XYZEF])(-?\d*\.?\d+)")
# What a toolpath may not have been sliced with: the app cannot undo it.
REQUIRED_SETTINGS = (("use_relative_e_distances", "1"), ("brim_type", "no_brim"),
                     ("skirt_loops", "0"), ("filament_shrink", "100%"),
                     ("enable_arc_fitting", "disabled"),
                     # toolpath::kSlicedFlowRatio
                     ("filament_flow_ratio", "0.98"))


@dataclass
class Part:
    """What the sliced model has to be."""

    kind: str                # names the toolpath in its header: "; helix-<kind> ..."
    size: int                # mm, the header's size
    span: float              # mm across X and Y
    nozzle: str
    height: float = None     # mm, checked when given
    marks_above: float = None  # mm; the app may change filament above it
    e_digits: int = 5
    settings: dict = field(default_factory=dict)  # over the nozzle's process profile


# The app changes filament at this line when the markings get their own color.
MARKS_LINE = "; marks"


def fail(message):
    sys.exit(f"{Path(sys.argv[0]).stem}: {message}")


def number(value, digits=3):
    text = f"{value:.{digits}f}".rstrip("0").rstrip(".")
    return "0" if text in ("-0", "") else text


def slice_model(orca, stl, part, work):
    process = work / f"p{part.nozzle}.json"
    settings = json.loads((PROFILES / process.name).read_text())
    process.write_text(json.dumps({**settings, **part.settings}))

    out = work / "out"
    out.mkdir()
    # No display and no session bus: Orca must never open a window.
    env = {k: v for k, v in os.environ.items()
           if k not in ("DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS")}
    result = subprocess.run(
        [orca, "--slice", "0", "--arrange", "1", "--orient", "0",
         "--datadir", str(work / "data"),
         "--load-settings", f"{PROFILES / f'm{part.nozzle}.json'};{process}",
         "--load-filaments", str(PROFILES / f"f{part.nozzle}.json"),
         "--outputdir", str(out), str(stl)],
        env=env, capture_output=True, text=True, timeout=300,
    )
    gcode = out / "plate_1.gcode"
    if result.returncode != 0 or not gcode.exists():
        fail(f"OrcaSlicer failed for {stl.name}:\n{result.stdout}\n{result.stderr}")
    gcode = gcode.read_text()
    for name, value in part.settings.items():
        if setting(gcode, name) != value:
            fail(f"the slicer used {name} = {setting(gcode, name)}, not {value}")
    return gcode


def setting(gcode, name):
    found = re.search(rf"^; {name} = (.*)$", gcode, re.MULTILINE)
    if not found:
        fail(f"the sliced file does not state {name}")
    return found.group(1).strip()


def estimated_seconds(gcode):
    text = setting(gcode, r"estimated printing time \(normal mode\)")
    units = {"d": 86400, "h": 3600, "m": 60, "s": 1}
    return sum(int(n) * units[u] for n, u in re.findall(r"(\d+)([dhms])", text))


def toolpath(gcode, marks_above):
    """The moves and fan commands of the executable block, as (command, words)."""
    block = re.search(
        r"^; EXECUTABLE_BLOCK_START$(.*?)^; EXECUTABLE_BLOCK_END$", gcode, re.M | re.S
    )
    if not block:
        fail("no executable block")
    layer = float(setting(gcode, "layer_height"))
    moves = []
    relative_e = False
    marked = marks_above is None
    for raw in block.group(1).splitlines():
        top = re.match(r";Z:([\d.]+)$", raw)
        # A layer belongs to the body or the markings by its middle, as it was sliced.
        if top and not marked and float(top.group(1)) - layer / 2 > marks_above:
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
        fail("no layer above the part's body")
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


def round_extrusion(moves, digits):
    """Rounds E, carrying what each move loses into the next: the total stays exact."""
    carry = 0.0
    for _, words in moves:
        if words and "E" in words:
            wanted = words["E"] + carry
            words["E"] = round(wanted, digits)
            carry = wanted - words["E"]


def build(gcode, part):
    """The asset's text for one sliced file, checked."""
    for name, wanted in REQUIRED_SETTINGS:
        if setting(gcode, name) != wanted:
            fail(f"{name} is {setting(gcode, name)}, not {wanted}")

    moves = toolpath(gcode, part.marks_above)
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
        if abs(span + line_width - part.span) > EXTENT_TOLERANCE_MM:
            fail(f"{part.kind} {part.size}: extent {span:.3f} does not match {part.span:g} mm")
    if max(abs(x0 + x1), abs(y0 + y1)) / 2 > CENTER_TOLERANCE_MM:
        fail(f"{part.kind} {part.size}: not centered")

    heights = sorted({float(z) for z in re.findall(r"^;Z:([\d.]+)$", gcode, re.M)})
    if part.height is not None and abs(heights[-1] - part.height) > 0.001:
        fail(f"{part.kind} {part.size}: the layers end at {heights[-1]} mm, not {part.height:g} mm")
    if part.e_digits < 5:
        round_extrusion(moves, part.e_digits)
    lines = [
        f"; helix-{part.kind} size={part.size} nozzle={part.nozzle}"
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
            lines.append(" ".join([command] + [
                f"{a}{number(v, part.e_digits if a == 'E' else 3)}" for a, v in words.items()]))
    return "\n".join(lines) + "\n"


def deterministic_gzip(text):
    """@p text gzipped by 7-Zip, about a tenth smaller than gzip -9, with a fixed header."""
    data = text.encode("ascii")
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "out.gz"
        subprocess.run(["7z", "a", "-tgzip", "-mx=9", "-mfb=258", "-mpass=15", "-bso0", "-bsp0",
                        "-si", str(out)], input=data, check=True)
        packed = out.read_bytes()
    body = 10
    if packed[3] & 0x08:  # a stored file name
        body = packed.index(b"\0", body) + 1
    result = b"\x1f\x8b\x08\0\0\0\0\0\x02\xff" + packed[body:]
    if gzip.decompress(result) != data:
        raise SystemExit("7z wrote a gzip file that does not read back")
    return result


def write_toolpath(orca, stl, part, work, path):
    """Slices `stl` in the empty folder `work` and writes the asset `path`."""
    work.mkdir()
    gcode = slice_model(orca, stl, part, work)
    data = deterministic_gzip(build(gcode, part))
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    print(f"{path.name}: {len(data)} bytes, {estimated_seconds(gcode)} s")


def add_orca_argument(parser):
    parser.add_argument("--orca", default=os.environ.get("ORCA_SLICER", "orca-slicer"))
