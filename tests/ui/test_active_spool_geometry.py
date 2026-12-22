# SPDX-License-Identifier: GPL-3.0-or-later

"""Active Spool home widget: the brand row is filled and every text row stays
inside the card (#1286)."""

from __future__ import annotations

import json
import time

import pytest

# The default mock dashboard as the app saves it, with active_spool at col 4,
# row 0, 2x1: the smallest span that takes the wide layout at 480x272.
_HOME_LAYOUT = json.loads('{"main_page_index":0,"next_page_id":1,"pages":[{"id":"main","widgets":[{"col":0,"colspan":2,"enabled":true,"id":"printer_image","row":0,"rowspan":2},{"col":0,"colspan":2,"enabled":true,"id":"print_status","row":2,"rowspan":2},{"col":2,"colspan":2,"enabled":true,"id":"tips","row":0,"rowspan":2},{"col":2,"colspan":1,"enabled":true,"id":"temperature","row":2,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"shutdown","row":-1,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"lock","row":-1,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"power_device","row":-1,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"network","row":-1,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"firmware_restart","row":-1,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"tool_switcher","row":-1,"rowspan":1},{"col":2,"colspan":1,"enabled":true,"id":"led","row":3,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"led_controls","row":-1,"rowspan":1},{"col":3,"colspan":1,"enabled":true,"id":"fan_stack","row":3,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"fan","row":-1,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"nozzle_temps","row":-1,"rowspan":2},{"col":-1,"colspan":1,"enabled":false,"id":"chamber_temperature","row":-1,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"temp_stack","row":-1,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"thermistor","row":-1,"rowspan":1},{"col":-1,"colspan":2,"enabled":false,"id":"temp_graph","row":-1,"rowspan":2},{"col":-1,"colspan":3,"enabled":false,"id":"preheat","row":-1,"rowspan":1},{"col":4,"colspan":1,"enabled":true,"id":"ams","row":3,"rowspan":1},{"col":4,"colspan":2,"enabled":true,"id":"active_spool","row":0,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"filament","row":-1,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"humidity","row":-1,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"width_sensor","row":-1,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"favorite_macro","row":-1,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"macros","row":-1,"rowspan":1},{"col":-1,"colspan":1,"enabled":false,"id":"motion","row":-1,"rowspan":1},{"col":-1,"colspan":2,"enabled":false,"id":"clock","row":-1,"rowspan":1},{"col":-1,"colspan":2,"enabled":false,"id":"control_buttons","row":-1,"rowspan":1},{"col":-1,"colspan":2,"enabled":false,"id":"job_queue","row":-1,"rowspan":2},{"col":-1,"colspan":1,"enabled":false,"id":"clog_detection","row":-1,"rowspan":1},{"col":-1,"colspan":2,"enabled":false,"id":"print_stats","row":-1,"rowspan":2},{"col":-1,"colspan":1,"enabled":false,"id":"gcode_console","row":-1,"rowspan":1},{"col":-1,"colspan":2,"enabled":false,"id":"camera","row":-1,"rowspan":2},{"col":5,"colspan":1,"enabled":true,"id":"notifications","row":3,"rowspan":1},{"col":2,"colspan":1,"enabled":false,"id":"bed_temperature","row":3,"rowspan":1}]}]}')

_LABELS = ("spoolman_material", "spoolman_brand_color", "spoolman_weight")


@pytest.mark.parametrize("size", ["480x272", "480x320", "800x480", "1024x600"])
def test_text_rows_are_filled_and_stay_inside_the_card(size, boot_app):
    # No filament system: the material comes from an external Spoolman spool.
    app = boot_app(size, home=_HOME_LAYOUT, HELIX_MOCK_AMS="none")
    # The spool arrives async and the labels are not subjects, so poll.
    deadline = time.monotonic() + 15.0
    while time.monotonic() < deadline:
        try:
            if (app.text("spoolman_brand_color") or "").strip():
                break
        except Exception:
            pass
        time.sleep(0.25)

    card = app.widget("spoolman_btn")
    # The non-scrollable box that clips pixels; it is tighter than the card.
    wide = app.widget("spoolman_wide_layout")
    for name in _LABELS:
        # An empty card would pass the containment checks.
        assert (app.text(name) or "").strip(), f"{size}: {name} is empty"
        label = app.widget(name)
        for box in (wide, card):
            assert label["y"] + label["h"] <= box["y"] + box["h"], (
                f"{size}: {name} {label} runs past the bottom of {box}")
            assert label["x"] + label["w"] <= box["x"] + box["w"], (
                f"{size}: {name} {label} runs past the right edge of {box}")
