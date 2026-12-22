# SPDX-License-Identifier: GPL-3.0-or-later

"""The bed mesh intro's material chips ("Heat the bed first") show their whole
labels: Cold, PLA, PETG and ABS / ASA each sit in a chip wide enough for the
label and its temperature, without dots, on every landscape size."""

from __future__ import annotations

import pytest

_CHIPS = ("mesh_heat_cold", "mesh_heat_pla", "mesh_heat_petg", "mesh_heat_abs")


@pytest.mark.parametrize("size", ["480x320", "480x400", "800x480", "1024x600"])
def test_material_chip_labels_fit(size, boot_app):
    app = boot_app(size)
    app.wait_for("nav_buttons_enabled", 1, timeout=30)
    app.navigate("controls")
    app.wait_idle()
    app.click("btn_bed_mesh")
    app.wait_idle()
    for chip in _CHIPS:
        path = app.geom(chip)["resolved_path"]
        # A label too narrow for its text ends in dots in place.
        shown = app.ctl("text", f"{path}/chip_label")["text"]
        assert "..." not in shown, (
            f"{size}: {chip} label draws as {shown!r}, so the chip is too narrow")
