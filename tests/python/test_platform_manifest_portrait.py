#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Portrait splash canvases, as the packager sees them.

scripts/platform_manifest.py decides which splash classes a package carries.
A portrait panel takes the largest portrait canvas that fits; every embedded
panel is landscape once rotated, so no embedded package may gain a portrait
canvas. tests/unit/test_prerender_size_class.cpp holds the compiled selector to
the same manifest rule.
"""

import re
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import platform_manifest as pm  # noqa: E402

MANIFEST = pm.load()


def _fixed_panel_ids():
    return [pid for pid, entry in MANIFEST["platforms"].items() if pm.has_fixed_panel(entry)]


def test_a_portrait_fixed_panel_ships_its_portrait_canvas(tmp_path):
    manifest = pm.load()
    manifest["platforms"]["k2"]["panel"]["rotate"] = 0  # 480x800 as the app sees it
    assert pm.splash_3d_classes_for(manifest, "k2") == ["medium-portrait"]


def test_every_portrait_class_has_a_canvas_size_and_a_generator_entry():
    classes = MANIFEST["size_classes"]
    src = (REPO_ROOT / "scripts" / "gen_splash_3d.py").read_text(encoding="utf-8")
    block = re.search(r"SCREEN_SIZES = \[(.*?)\]", src, re.S).group(1)
    gen = {m[0]: (int(m[1]), int(m[2]))
           for m in re.findall(r'\("([a-z_-]+)",\s*(\d+),\s*(\d+),', block)}
    for name in classes["splash_portrait"]:
        w = classes["splash_composite_width"][name]
        h = classes["splash_composite_height"][name]
        assert h > w, name
        assert gen.get(name) == (w, h), name


def _splash_generator():
    import gen_splash_3d
    return gen_splash_3d


def _content_width_fraction(gen, canvas):
    left, right = gen.find_content_columns(canvas, gen.sample_edge_color(canvas))
    return (right - left) / canvas.size[0]


