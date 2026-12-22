# SPDX-License-Identifier: GPL-3.0-or-later

"""Motion overlay with the widest coordinates: title, readout, jog pad and jog
mode labels all fit, on landscape and portrait screens."""

from __future__ import annotations

import pytest

from helix.app import HelixApp, HelixCtlError

# (size, jog pad diameter floor, title width floor, check the jog mode labels).
# The pad floors sit 2px under the measured size; a title floor is the natural
# width of "MOTION" in the heading face. None skips that check.
_LANDSCAPE = [
    ("480x272", 184, None, False),
    ("480x320", 234, 64, False),
    ("480x400", None, 82, True),
    ("800x480", 339, 104, True),
    ("1024x600", 430, 112, True),
]

# 1/100 mm: the widest realistic readout, 3 digits + 2 decimals per axis.
_WIDE_XY = 35000
_WIDE_Z = 25000


def _right(w: dict) -> int:
    return w["x"] + w["w"]


def _bottom(w: dict) -> int:
    return w["y"] + w["h"]


def _open_motion(app: HelixApp) -> None:
    # A fresh boot can reach this before the mock finishes connecting, and
    # navigate is refused while nav_buttons_enabled is 0.
    app.wait_for("nav_buttons_enabled", 1, timeout=30)
    app.navigate("controls")
    app.wait_idle()
    # Portrait hides the Motion button and the Position card opens Motion; the
    # landscape layouts keep the button.
    try:
        app.click("btn_motion")
        opener = "btn_motion"
    except HelixCtlError:
        app.click("card_position")
        opener = "card_position"
    app.wait_idle()
    assert "motion_panel" in app.current().get("overlays", []), (
        f"clicking {opener} did not open the motion overlay")
    app.freeze()
    app.set("gcode_position_x", _WIDE_XY)
    app.set("gcode_position_y", _WIDE_XY)
    app.set("gcode_position_z", _WIDE_Z)
    app.wait_idle()


def _assert_wide_values_rendered(app: HelixApp, prefix: str) -> None:
    """Geometry read before the widest values land proves nothing."""
    app.wait_idle()
    assert app.text(f"{prefix}_x") == "350.00"
    assert app.text(f"{prefix}_z") == "250.00"


@pytest.mark.parametrize("size,pad_floor,title_floor,jog_labels", _LANDSCAPE,
                         ids=[row[0] for row in _LANDSCAPE])
def test_landscape_motion_fits(size, pad_floor, title_floor, jog_labels, boot_app):
    app = boot_app(size)
    _open_motion(app)

    if pad_floor:
        _assert_wide_values_rendered(app, "header_pos")
        title = app.widget("header_title")
        coords = app.widget("header_coords")
        assert coords["hidden"] is False, f"{size}: header coords hidden in landscape"
        # The cog only exists from the SMALL tier up; below it the header's own
        # right edge is the limit.
        try:
            next_left = app.widget("btn_motion_settings")["x"]
        except HelixCtlError:
            next_left = _right(app.widget("overlay_header"))
        assert _right(coords) + 4 <= next_left, (
            f"{size}: coords end at {_right(coords)}, into the widget at {next_left}")
        assert _right(title) <= coords["x"], f"{size}: title overlaps coords at {coords['x']}"
        pad = app.widget("jog_pad")
        assert pad["w"] >= pad_floor and pad["h"] >= pad_floor, (
            f"{size}: jog pad is {pad['w']}x{pad['h']}, floor is {pad_floor}")

    if title_floor:
        width = app.widget("header_title")["w"]
        assert width >= title_floor, (
            f"{size}: the readout squeezes the title to {width}px, floor {title_floor}px")

    if jog_labels:
        for name in ("jog_mode_fine", "jog_mode_coarse", "jog_mode_turbo"):
            widgets = app.geom(name, 2)["widgets"]
            labels = [w for w in widgets[1:]
                      if not w["hidden"] and not w["name"].endswith("_icon")]
            assert labels, f"{size}: {name} shows no label"
            for label in labels:
                assert label["w"] <= widgets[0]["content_w"], (
                    f"{size}: {name} label is {label['w']}px wide in a "
                    f"{widgets[0]['content_w']}px content box, so it clips")


@pytest.mark.parametrize("size", ["272x480", "320x480"])
def test_portrait_strips_stack_and_fit(size, boot_app):
    app = boot_app(size)
    _open_motion(app)
    _assert_wide_values_rendered(app, "row_pos")

    def absent(*names):
        for name in names:
            with pytest.raises(HelixCtlError):
                app.geom(name)

    # No header-slot coords, no Z row under the pad, no Move actions here.
    absent("header_coords", "z_row", "move_park")
    header = app.widget("overlay_header")
    strip = app.widget("coord_row")
    assert strip["y"] >= _bottom(header), f"{size}: coordinate strip overlaps the header"
    assert strip["w"] >= header["w"] - 2, f"{size}: coordinate strip is not full width"

    # The pad and the Z column share a row without overlapping.
    pad = app.widget("jog_pad")
    z_col = app.widget("z_column")
    assert pad["w"] <= app.widget("jog_pad_wrapper")["w"] + 2, f"{size}: pad spills its wrapper"
    assert z_col["x"] + 2 >= _right(pad), f"{size}: the pad overlaps the Z column"

    content = app.widget("overlay_content")
    assert all(v == 0 for v in content["scroll"].values()), (
        f"{size}: overlay scrolled {content['scroll']}")
    bottom = app.widget("bottom_row")
    assert _bottom(bottom) <= _bottom(app.widget("motion_panel")), (
        f"{size}: bottom row runs past the panel")

    # On Move, Park and Motors off join QGL in the bottom row.
    app.set("motion_tab", 1)
    app.wait_idle()
    absent("move_actions", "jog_mode_fine")
    park = app.widget("move_park")
    motors = app.widget("move_motors_off")
    qgl = app.widget("btn_qgl")
    assert park["y"] == motors["y"] == qgl["y"] == bottom["y"], f"{size}: not one bottom row"
    assert _right(park) <= motors["x"] and _right(motors) <= qgl["x"], (
        f"{size}: bottom row order is not Park, Motors off, QGL")
    assert _bottom(app.widget("move_grid")) <= bottom["y"], (
        f"{size}: the grid runs past the bottom row")
