#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Writes assets/config/layout_templates/{glance,pro}.json from compact per-grid layouts.

The JSON files are generated: change a layout here and rerun
    scripts/gen_layout_templates.py
tests/python/test_gen_layout_templates.py fails when they differ.

Each layout is a list of (name, col, row, colspan, rowspan) for one measured
grid; a name starting with "@" is a slot, whose alternatives are built from
the regions it is given. Placement keys sharing one layout are listed
together. Every layout must cover its grid exactly, less declared gaps.
"""
import json
import sys
from collections import OrderedDict
from pathlib import Path

OUT = sys.argv[1] if len(sys.argv) > 1 else str(
    Path(__file__).resolve().parent.parent / "assets/config/layout_templates")

TOOL = {"id": "tool_switcher", "requires": ["ams_is_tool_changer"]}


def env_cells(w, h):
    """ENV_FIL cells tiling a w x h region, 2 or 4 wide, at most 5."""
    cw = 2 if w <= 10 else 4
    ch = h if h <= 4 else 4
    cells = []
    for r in range(0, h - ch + 1, ch):
        for c in range(0, w - cw + 1, cw):
            cells.append({"candidates": "ENV_FIL", "at": [c, r, cw, ch]})
    assert 1 <= len(cells) <= 5, (w, h, len(cells))
    return cells


def spool_alternatives(regions):
    alts = []
    for w, h in sorted(regions, key=lambda wh: (-wh[0] * wh[1], -wh[0])):
        tw, th = min(w, 8), min(h, 4)
        lead = [[0, 0, tw, th]]
        rest = env_cells(w - tw, h) if w - tw >= 2 else []
        for c in rest:
            c["at"][0] += tw
        alts.append({"cells": [{"candidates": [TOOL], "at": lead[0]}] + rest})
        rest = env_cells(w - tw, h) if w - tw >= 2 else []
        for c in rest:
            c["at"][0] += tw
        alts.append({"cells": [{"candidates": ["ams"], "at": lead[0]}] + rest})
        alts.append({"cells": env_cells(w, h)})
    return alts


def mesh_alternatives(regions):
    alts = []
    for w, h in sorted(regions, key=lambda wh: (-wh[0] * wh[1], -wh[0])):
        alts.append({"cells": [{"candidates": ["bed_mesh_tile"], "at": [0, 0, w, h]}]})
        sf = [{"candidates": ["speed_flow"], "at": [0, 0, min(w, 8), min(h, 4)]}]
        if h > 4:
            sf.append({"candidates": ["motion"], "at": [0, 4, w, h - 4]})
        alts.append({"cells": sf})
    return alts


SLOT_BUILDERS = {"@fil": spool_alternatives, "@spool": spool_alternatives,
                 "@mesh": mesh_alternatives}


def build_scope(layouts, disabled, gaps):
    """layouts: list of (keys, entries). Returns (anchors, disabled, gaps)."""
    anchors = OrderedDict()
    regions = {}
    dis = OrderedDict()
    gap = OrderedDict()
    for keys, entries in layouts:
        grid = None
        seen = set()
        for name, c, r, w, h in entries:
            assert name not in seen, (keys, name)
            seen.add(name)
            a = anchors.setdefault(name, OrderedDict())
            for k in keys:
                a[k] = {"col": c, "row": r, "colspan": w, "rowspan": h}
            if name.startswith("@"):
                regions.setdefault(name, set()).add((w, h))
        for k in keys:
            dis[k] = disabled + (["temperature"] if k.endswith(TC) and disabled else [])
            gap[k] = gaps.get(keys[0], [])
    # An anchor a layout leaves out says so for that layout's keys: without a
    # null there it would fall back to its tier's placement.
    all_keys = [k for keys, _ in layouts for k in keys]
    for placements in anchors.values():
        for k in all_keys:
            placements.setdefault(k, None)
    out = []
    for name, placements in anchors.items():
        if name.startswith("@"):
            out.append(OrderedDict([("slot", name[1:]), ("placements", placements),
                                    ("alternatives", SLOT_BUILDERS[name](regions[name]))]))
        else:
            out.append(OrderedDict([("id", name), ("placements", placements)]))
    return out, dis, gap


def coverage_check(label, keys, entries, cols, rows, gaps=()):
    cells = {}
    for name, c, r, w, h in list(entries) + [("gap", *g) for g in gaps]:
        assert c >= 0 and r >= 0 and c + w <= cols and r + h <= rows, (label, keys, name)
        for y in range(r, r + h):
            for x in range(c, c + w):
                assert (x, y) not in cells, (label, keys, name, cells[(x, y)], x, y)
                cells[(x, y)] = name
    missing = [(x, y) for y in range(rows) for x in range(cols) if (x, y) not in cells]
    assert not missing, (label, keys, missing[:6])


TC = "+ams_is_tool_changer"


def tool_changer_layouts(layouts):
    """A tool changer's switcher shows every tool's temperature, so the nozzle
    tile goes, as in the default table, and the bed tile takes its cells."""
    out = []
    for keys, entries, grid in layouts:
        by = {e[0]: e for e in entries}
        t, b = by.get("temperature"), by.get("bed_temperature")
        if not t or not b:
            continue
        _, tc, tr, tw, th = t
        _, bc, br, bw, bh = b
        if tr == br and th == bh and tc + tw == bc:
            merged = ("bed_temperature", tc, tr, tw + bw, th)
        elif tc == bc and tw == bw and tr + th == br:
            merged = ("bed_temperature", tc, tr, tw, th + bh)
        else:
            raise AssertionError(("temperature and bed do not merge", keys))
        rest = [e for e in entries if e[0] not in ("temperature", "bed_temperature")]
        out.append((tuple(k + TC for k in keys), rest + [merged], grid))
    return out


def write(name, version, scopes, comment):
    doc = OrderedDict([("_comment", comment), ("version", version), ("whole", True)])
    variants = OrderedDict()
    for scope, (layouts, disabled, gaps) in scopes.items():
        tc = tool_changer_layouts(layouts) if name == "glance" else []
        for keys, entries, grid in tc:
            gaps = dict(gaps)
            base_key = keys[0][: -len(TC)]
            if base_key in gaps:
                gaps[keys[0]] = gaps[base_key]
        layouts = layouts + tc
        for keys, entries, grid in layouts:
            coverage_check(name + ":" + scope, keys, entries, *grid, gaps.get(keys[0], []))
        anchors, dis, gap = build_scope([(k, e) for k, e, _ in layouts], disabled, gaps)
        body = OrderedDict([("anchors", anchors), ("disabled", dis), ("gaps", gap)])
        if scope == "base":
            doc.update(body)
        else:
            variants[scope] = body
    doc["variants"] = variants
    with open(f"{OUT}/{name}.json", "w") as f:
        f.write(dump(doc))
        f.write("\n")


def dump(doc):
    """Objects expanded to the scope level, one anchor per line, the rest compact."""
    def fmt(v, ind, key=None):
        pad = "  " * ind
        if key == "anchors":
            body = ",\n".join(pad + "  " + json.dumps(a) for a in v)
            return "[\n" + body + "\n" + pad + "]"
        if isinstance(v, dict) and key in (None, "variants", "portrait", "ultrawide"):
            items = [f'{pad}  {json.dumps(k)}: {fmt(x, ind + 1, k)}' for k, x in v.items()]
            return "{\n" + ",\n".join(items) + "\n" + pad + "}"
        return json.dumps(v)
    return fmt(doc, 0)


# ---------------------------------------------------------------- Glance
# A tall Print Status, the printer picture, the temperatures, alerts and the
# filament slot. No graph, no fans.
G_DIS = ["temp_graph", "fan_stack"]
glance_base = [
    (("micro", "medium", "tiny@12x8"), [("print_status", 0, 0, 6, 8), ("printer_image", 6, 0, 6, 4),
        ("temperature", 6, 4, 2, 2), ("bed_temperature", 8, 4, 2, 2),
        ("notifications", 10, 4, 2, 2), ("@fil", 6, 6, 6, 2)], (12, 8)),
    (("micro@8x6",), [("print_status", 0, 0, 4, 6), ("printer_image", 4, 0, 4, 2),
        ("temperature", 4, 2, 2, 2), ("bed_temperature", 6, 2, 2, 2),
        ("notifications", 4, 4, 2, 2), ("@fil", 6, 4, 2, 2)], (8, 6)),
    (("tiny",), [("print_status", 0, 0, 6, 8), ("printer_image", 6, 0, 4, 4),
        ("temperature", 6, 4, 2, 2), ("bed_temperature", 8, 4, 2, 2),
        ("notifications", 6, 6, 2, 2), ("@fil", 8, 6, 2, 2)], (10, 8)),
    (("small",), [("print_status", 0, 0, 6, 10), ("printer_image", 6, 0, 4, 6),
        ("temperature", 6, 6, 2, 2), ("bed_temperature", 8, 6, 2, 2),
        ("notifications", 6, 8, 2, 2), ("@fil", 8, 8, 2, 2)], (10, 10)),
    (("tiny@14x10", "small@14x10", "large@14x10", "xlarge@14x10"), [("print_status", 0, 0, 8, 10),
        ("printer_image", 8, 0, 6, 6), ("temperature", 8, 6, 2, 2),
        ("bed_temperature", 10, 6, 2, 2), ("notifications", 12, 6, 2, 2),
        ("@fil", 8, 8, 6, 2)], (14, 10)),
    (("medium@14x8", "tiny@14x8", "micro@14x8"), [("print_status", 0, 0, 8, 8), ("printer_image", 8, 0, 6, 4),
        ("temperature", 8, 4, 2, 2), ("bed_temperature", 10, 4, 2, 2),
        ("notifications", 12, 4, 2, 2), ("@fil", 8, 6, 6, 2)], (14, 8)),
    (("xlarge@14x12",), [("print_status", 0, 0, 8, 12), ("printer_image", 8, 0, 6, 8),
        ("temperature", 8, 8, 2, 2), ("bed_temperature", 10, 8, 2, 2),
        ("notifications", 12, 8, 2, 2), ("@fil", 8, 10, 6, 2)], (14, 12)),
    (("large", "xlarge", "small@16x10", "large@16x10", "xlarge@16x10"), [("print_status", 0, 0, 8, 10),
        ("printer_image", 8, 0, 8, 6), ("temperature", 8, 6, 2, 2),
        ("bed_temperature", 10, 6, 2, 2), ("notifications", 12, 6, 4, 2),
        ("@fil", 8, 8, 8, 2)], (16, 10)),
    (("xxlarge",), [("print_status", 0, 0, 12, 14), ("printer_image", 12, 0, 12, 10),
        ("temperature", 12, 10, 4, 2), ("bed_temperature", 16, 10, 4, 2),
        ("notifications", 20, 10, 4, 2), ("@fil", 12, 12, 12, 2)], (24, 14)),
    (("xxlarge@16x14", "xlarge@16x14"), [("print_status", 0, 0, 8, 14),
        ("printer_image", 8, 0, 8, 8), ("temperature", 8, 8, 4, 2),
        ("bed_temperature", 12, 8, 4, 2), ("notifications", 8, 10, 8, 2),
        ("@fil", 8, 12, 8, 2)], (16, 14)),
]
glance_portrait = [
    (("micro", "medium", "tiny@8x12"), [("printer_image", 0, 0, 4, 4), ("temperature", 4, 0, 2, 2),
        ("bed_temperature", 6, 0, 2, 2), ("notifications", 4, 2, 2, 2), ("@fil", 6, 2, 2, 2),
        ("print_status", 0, 4, 8, 8)], (8, 12)),
    (("tiny",), [("printer_image", 0, 0, 4, 4), ("temperature", 4, 0, 2, 2),
        ("bed_temperature", 6, 0, 2, 2), ("notifications", 4, 2, 2, 2), ("@fil", 6, 2, 2, 2),
        ("print_status", 0, 4, 8, 6)], (8, 10)),
    (("tiny@8x14",), [("printer_image", 0, 0, 4, 4), ("temperature", 4, 0, 2, 2),
        ("bed_temperature", 6, 0, 2, 2), ("notifications", 4, 2, 2, 2), ("@fil", 6, 2, 2, 2),
        ("print_status", 0, 4, 8, 10)], (8, 14)),
    (("small",), [("printer_image", 0, 0, 4, 4), ("temperature", 4, 0, 2, 2),
        ("bed_temperature", 6, 0, 2, 2), ("notifications", 8, 0, 2, 2), ("@fil", 4, 2, 6, 2),
        ("print_status", 0, 4, 10, 6)], (10, 10)),
    (("large", "tiny@10x14", "small@10x14"), [("printer_image", 0, 0, 6, 6), ("temperature", 6, 0, 4, 2),
        ("bed_temperature", 6, 2, 4, 2), ("notifications", 6, 4, 4, 2),
        ("print_status", 0, 6, 10, 6), ("@fil", 0, 12, 10, 2)], (10, 14)),
    (("xlarge",), [("printer_image", 0, 0, 6, 6), ("temperature", 6, 0, 4, 2),
        ("bed_temperature", 6, 2, 4, 2), ("notifications", 6, 4, 4, 2),
        ("print_status", 0, 6, 10, 8), ("@fil", 0, 14, 10, 2)], (10, 16)),
    (("large@10x20",), [("printer_image", 0, 0, 6, 6), ("temperature", 6, 0, 4, 2),
        ("bed_temperature", 6, 2, 4, 2), ("notifications", 6, 4, 4, 2),
        ("print_status", 0, 6, 10, 12), ("@fil", 0, 18, 10, 2)], (10, 20)),
    (("xxlarge",), [("printer_image", 0, 0, 8, 8), ("temperature", 8, 0, 6, 4),
        ("bed_temperature", 8, 4, 6, 4), ("print_status", 0, 8, 14, 12),
        ("notifications", 0, 20, 6, 4), ("@fil", 6, 20, 8, 4)], (14, 24)),
    (("xxlarge@14x32",), [("printer_image", 0, 0, 8, 8), ("temperature", 8, 0, 6, 4),
        ("bed_temperature", 8, 4, 6, 4), ("print_status", 0, 8, 14, 20),
        ("notifications", 0, 28, 6, 4), ("@fil", 6, 28, 8, 4)], (14, 32)),
    (("small@10x44",), [("printer_image", 0, 0, 10, 8), ("temperature", 0, 8, 4, 2),
        ("bed_temperature", 4, 8, 4, 2), ("notifications", 8, 8, 2, 2),
        ("@fil", 0, 10, 10, 2), ("print_status", 0, 12, 10, 16)], (10, 44)),
    (("tiny@8x34",), [("printer_image", 0, 0, 8, 6), ("temperature", 0, 6, 2, 2),
        ("bed_temperature", 2, 6, 2, 2), ("notifications", 4, 6, 2, 2), ("@fil", 6, 6, 2, 2),
        ("print_status", 0, 8, 8, 16)], (8, 34)),
]
glance_portrait_gaps = {"small@10x44": [[0, 28, 10, 16]], "tiny@8x34": [[0, 24, 8, 10]]}
glance_ultrawide = [
    (("tiny",), [("printer_image", 0, 0, 8, 8), ("print_status", 8, 0, 16, 8),
        ("temperature", 24, 0, 4, 4), ("bed_temperature", 28, 0, 4, 4),
        ("notifications", 32, 0, 4, 4), ("@fil", 24, 4, 12, 4)], (36, 8)),
    (("medium",), [("printer_image", 0, 0, 8, 8), ("print_status", 8, 0, 10, 8),
        ("temperature", 18, 0, 4, 4), ("bed_temperature", 22, 0, 4, 4),
        ("notifications", 26, 0, 4, 4), ("@fil", 18, 4, 12, 4)], (30, 8)),
    (("small",), [("printer_image", 0, 0, 12, 10), ("print_status", 12, 0, 22, 10),
        ("temperature", 34, 0, 4, 6), ("bed_temperature", 38, 0, 4, 6),
        ("notifications", 42, 0, 4, 6), ("@fil", 34, 6, 12, 4)], (46, 10)),
    (("xlarge",), [("printer_image", 0, 0, 10, 10), ("print_status", 10, 0, 12, 10),
        ("temperature", 22, 0, 4, 6), ("bed_temperature", 26, 0, 4, 6),
        ("notifications", 30, 0, 4, 6), ("@fil", 22, 6, 12, 4)], (34, 10)),
]

write("glance", 2, OrderedDict([
    ("base", (glance_base, G_DIS, {})),
    ("portrait", (glance_portrait, G_DIS, glance_portrait_gaps)),
    ("ultrawide", (glance_ultrawide, G_DIS, {})),
]), "Glance: read from across the room. A tall Print Status, the printer picture, the "
    "temperatures, alerts and the filament slot; no graph, no fans. A whole template: "
    "it replaces the default table's anchors, disabled lists, gaps and variants, and "
    "keeps its candidate lists. Keys and slots as in default_layout.json.")

# ---------------------------------------------------------------- Pro
# Dense, from medium up: the graph, mesh, fans, macros, console and Z offset.
pro_base = [
    (("medium",), [("printer_image", 0, 0, 4, 4), ("temperature", 4, 0, 2, 2),
        ("bed_temperature", 6, 0, 2, 2), ("fan_stack", 8, 0, 2, 2),
        ("notifications", 10, 0, 2, 2), ("z_offset", 4, 2, 4, 2), ("macros", 8, 2, 4, 2),
        ("print_status", 0, 4, 4, 4), ("temp_graph", 4, 4, 4, 4), ("@spool", 8, 4, 4, 2),
        ("@mesh", 8, 6, 4, 2)], (12, 8)),
    (("medium@14x8",), [("printer_image", 0, 0, 4, 4), ("temperature", 4, 0, 2, 2),
        ("bed_temperature", 6, 0, 2, 2), ("fan_stack", 8, 0, 2, 2),
        ("notifications", 10, 0, 4, 2), ("z_offset", 4, 2, 4, 2), ("macros", 8, 2, 6, 2),
        ("print_status", 0, 4, 4, 4), ("temp_graph", 4, 4, 6, 4), ("@spool", 10, 4, 4, 2),
        ("@mesh", 10, 6, 4, 2)], (14, 8)),
    (("large", "xlarge", "large@16x10", "xlarge@16x10"), [("printer_image", 0, 0, 4, 4),
        ("temperature", 4, 0, 2, 2), ("bed_temperature", 6, 0, 2, 2),
        ("fan_stack", 8, 0, 2, 2), ("notifications", 10, 0, 2, 2), ("@spool", 12, 0, 4, 2),
        ("z_offset", 4, 2, 4, 2), ("macros", 8, 2, 4, 2), ("gcode_console", 12, 2, 4, 4),
        ("print_status", 0, 4, 6, 6), ("temp_graph", 6, 4, 6, 6), ("@mesh", 12, 6, 4, 4)],
        (16, 10)),
    (("large@14x10", "xlarge@14x10"), [("printer_image", 0, 0, 4, 4),
        ("temperature", 4, 0, 2, 2), ("bed_temperature", 6, 0, 2, 2),
        ("fan_stack", 8, 0, 2, 2), ("notifications", 10, 0, 2, 2), ("@spool", 12, 0, 2, 2),
        ("z_offset", 4, 2, 4, 2), ("macros", 8, 2, 6, 2), ("print_status", 0, 4, 4, 6),
        ("temp_graph", 4, 4, 6, 6), ("gcode_console", 10, 4, 4, 4), ("@mesh", 10, 8, 4, 2)],
        (14, 10)),
    (("xlarge@14x12",), [("printer_image", 0, 0, 4, 4), ("temperature", 4, 0, 2, 2),
        ("bed_temperature", 6, 0, 2, 2), ("fan_stack", 8, 0, 2, 2),
        ("notifications", 10, 0, 2, 2), ("@spool", 12, 0, 2, 2), ("z_offset", 4, 2, 4, 2),
        ("macros", 8, 2, 6, 2), ("print_status", 0, 4, 4, 8), ("temp_graph", 4, 4, 6, 8),
        ("gcode_console", 10, 4, 4, 6), ("@mesh", 10, 10, 4, 2)], (14, 12)),
    (("xxlarge",), [("printer_image", 0, 0, 6, 6), ("print_status", 6, 0, 8, 6),
        ("temperature", 14, 0, 2, 2), ("bed_temperature", 16, 0, 2, 2),
        ("fan_stack", 18, 0, 2, 2), ("notifications", 20, 0, 4, 2), ("@spool", 14, 2, 4, 2),
        ("z_offset", 18, 2, 6, 2), ("macros", 14, 4, 10, 2), ("temp_graph", 0, 6, 10, 8),
        ("@mesh", 10, 6, 6, 4), ("motion", 10, 10, 6, 4), ("gcode_console", 16, 6, 8, 8)],
        (24, 14)),
    (("xxlarge@16x14", "xlarge@16x14"), [("printer_image", 0, 0, 6, 6),
        ("print_status", 6, 0, 6, 6), ("temperature", 12, 0, 2, 2),
        ("bed_temperature", 14, 0, 2, 2), ("fan_stack", 12, 2, 2, 2),
        ("notifications", 14, 2, 2, 2), ("@spool", 12, 4, 4, 2), ("temp_graph", 0, 6, 8, 8),
        ("z_offset", 8, 6, 8, 2), ("macros", 8, 8, 8, 2), ("@mesh", 8, 10, 4, 4),
        ("gcode_console", 12, 10, 4, 4)], (16, 14)),
]
pro_portrait = [
    (("medium",), [("printer_image", 0, 0, 4, 4), ("temperature", 4, 0, 2, 2),
        ("bed_temperature", 6, 0, 2, 2), ("fan_stack", 4, 2, 2, 2),
        ("notifications", 6, 2, 2, 2), ("print_status", 0, 4, 8, 4), ("z_offset", 0, 8, 4, 2),
        ("macros", 4, 8, 4, 2), ("temp_graph", 0, 10, 4, 2), ("@spool", 4, 10, 4, 2)],
        (8, 12)),
    (("large",), [("printer_image", 0, 0, 4, 4), ("temperature", 4, 0, 2, 2),
        ("bed_temperature", 6, 0, 2, 2), ("fan_stack", 8, 0, 2, 2),
        ("notifications", 4, 2, 2, 2), ("@spool", 6, 2, 4, 2), ("print_status", 0, 4, 10, 4),
        ("z_offset", 0, 8, 4, 2), ("macros", 4, 8, 6, 2), ("temp_graph", 0, 10, 6, 4),
        ("@mesh", 6, 10, 4, 4)], (10, 14)),
    (("xlarge",), [("printer_image", 0, 0, 4, 4), ("temperature", 4, 0, 2, 2),
        ("bed_temperature", 6, 0, 2, 2), ("fan_stack", 8, 0, 2, 2),
        ("notifications", 4, 2, 2, 2), ("@spool", 6, 2, 4, 2), ("print_status", 0, 4, 10, 4),
        ("z_offset", 0, 8, 4, 2), ("macros", 4, 8, 6, 2), ("temp_graph", 0, 10, 6, 6),
        ("@mesh", 6, 10, 4, 4), ("gcode_console", 6, 14, 4, 2)], (10, 16)),
    (("large@10x20",), [("printer_image", 0, 0, 4, 4), ("temperature", 4, 0, 2, 2),
        ("bed_temperature", 6, 0, 2, 2), ("fan_stack", 8, 0, 2, 2),
        ("notifications", 4, 2, 2, 2), ("@spool", 6, 2, 4, 2), ("print_status", 0, 4, 10, 4),
        ("z_offset", 0, 8, 4, 2), ("macros", 4, 8, 6, 2), ("temp_graph", 0, 10, 6, 6),
        ("@mesh", 6, 10, 4, 4), ("gcode_console", 6, 14, 4, 6), ("motion", 0, 16, 6, 4)],
        (10, 20)),
    (("xxlarge",), [("printer_image", 0, 0, 6, 6), ("temperature", 6, 0, 2, 2),
        ("bed_temperature", 8, 0, 2, 2), ("fan_stack", 10, 0, 2, 2),
        ("notifications", 12, 0, 2, 2), ("@spool", 6, 2, 4, 2), ("z_offset", 10, 2, 4, 2),
        ("macros", 6, 4, 8, 2), ("print_status", 0, 6, 14, 6), ("temp_graph", 0, 12, 8, 6),
        ("@mesh", 8, 12, 6, 4), ("motion", 8, 16, 6, 2), ("gcode_console", 0, 18, 14, 6)],
        (14, 24)),
    (("xxlarge@14x32",), [("printer_image", 0, 0, 6, 6), ("temperature", 6, 0, 2, 2),
        ("bed_temperature", 8, 0, 2, 2), ("fan_stack", 10, 0, 2, 2),
        ("notifications", 12, 0, 2, 2), ("@spool", 6, 2, 4, 2), ("z_offset", 10, 2, 4, 2),
        ("macros", 6, 4, 8, 2), ("print_status", 0, 6, 14, 8), ("temp_graph", 0, 14, 8, 8),
        ("@mesh", 8, 14, 6, 4), ("motion", 8, 18, 6, 4), ("gcode_console", 0, 22, 14, 10)],
        (14, 32)),
]
pro_ultrawide = [
    (("medium",), [("printer_image", 0, 0, 6, 4), ("print_status", 0, 4, 6, 4),
        ("temp_graph", 6, 0, 10, 8), ("temperature", 16, 0, 2, 2),
        ("bed_temperature", 18, 0, 2, 2), ("fan_stack", 20, 0, 2, 2),
        ("notifications", 22, 0, 2, 2), ("@spool", 24, 0, 6, 2), ("z_offset", 16, 2, 4, 2),
        ("macros", 20, 2, 10, 2), ("@mesh", 16, 4, 6, 4), ("gcode_console", 22, 4, 8, 4)],
        (30, 8)),
    (("xlarge",), [("printer_image", 0, 0, 8, 6), ("print_status", 0, 6, 8, 4),
        ("temp_graph", 8, 0, 10, 6), ("gcode_console", 8, 6, 10, 4),
        ("temperature", 18, 0, 2, 2), ("bed_temperature", 20, 0, 2, 2),
        ("fan_stack", 22, 0, 2, 2), ("notifications", 24, 0, 2, 2), ("@spool", 26, 0, 8, 2),
        ("z_offset", 18, 2, 8, 2), ("macros", 26, 2, 8, 2), ("@mesh", 18, 4, 8, 6),
        ("motion", 26, 4, 8, 6)], (34, 10)),
]

write("pro", 1, OrderedDict([
    ("base", (pro_base, [], {})),
    ("portrait", (pro_portrait, [], {})),
    ("ultrawide", (pro_ultrawide, [], {})),
]), "Pro: dense, for people who drive the printer from the screen: the graph, fans, "
    "mesh, macros, console and Z offset. Offered from the medium tier (800x480) up; "
    "below it a Pro page resolves as the default table. A whole template, keys and "
    "slots as in default_layout.json.")
