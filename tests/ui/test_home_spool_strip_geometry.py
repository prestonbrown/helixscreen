# SPDX-License-Identifier: GPL-3.0-or-later

"""The home spool strip with more lanes than fit: it scrolls sideways, and what
shows at rest is whole.

  - the pinned External label (an engaged bypass with no spool on it) is drawn
    in the same face as the lane labels the cells were sized for, so it is not
    dotted ("Exte...")
  - no lane stands cut off at the viewport's right edge showing a sliver of its
    label

The home page is this test's own: one Filament tile, three tracks tall, so its
spool view draws a scrolling strip under the caption whatever the default
layout gives the tile.
"""

from __future__ import annotations

import pytest

# Tracks across that give the tile a strip about 230px wide at each size: the
# portrait grid's tracks are narrower.
_TILE_COLSPAN = {"800x480": 4, "480x800": 6}


def _home_layout(colspan: int) -> dict:
    return {
        "grid": "12x8",
        "main_page_index": 0,
        "next_page_id": 1,
        "pages": [{"id": "main", "widgets": [
            {"id": "ams", "enabled": True, "col": 0, "row": 0,
             "colspan": colspan, "rowspan": 3},
        ]}],
    }


@pytest.mark.parametrize("size", ["800x480", "480x800"])
def test_scrolling_strip_shows_whole_labels(size, boot_app):
    # The strip draws the bypass only while it is in use or holds a spool.
    app = boot_app(size, home=_home_layout(_TILE_COLSPAN[size]), HELIX_MOCK_AMS_STATE="bypass")
    app.wait_for("nav_buttons_enabled", 1, timeout=30)
    # The mock unloads its lane, then engages the bypass.
    app.wait_for("ams_bypass_active", 1, timeout=60)
    app.navigate("home")
    app.wait_idle()
    scroller = app.widget("ams_spools_container")
    assert not scroller["hidden"], f"{size}: the tile draws no spool view"
    assert scroller["scroll"]["right"] > 0, (
        f"{size}: every lane fits the strip, so nothing here scrolls")
    lane = app.widget("spool_material_0")
    external = app.widget("bypass_material")
    assert external["h"] == lane["h"], (
        f"{size}: External label line is {external['h']}px, a lane's is "
        f"{lane['h']}px: it is drawn in another face than its cell was sized for")
    right = scroller["x"] + scroller["w"]
    for i in range(8):
        try:
            cell = app.widget(f"spool_cell_{i}")
        except Exception:
            break
        if cell["hidden"] or cell["x"] >= right:
            continue  # not drawn, or scrolled out of view entirely
        assert cell["x"] + cell["w"] <= right, (
            f"{size}: lane {i} runs {cell['x'] + cell['w'] - right}px past the "
            "strip's edge, leaving a cut-off label")
