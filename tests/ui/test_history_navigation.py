# SPDX-License-Identifier: GPL-3.0-or-later

"""Print history: reaching the full list, and coming back to it.

  - the dashboard's View Full History control sits wholly inside the screen
    with nothing scrolled, at every landscape size, and a real tap on it opens
    the full list
  - Back from a job's detail lands on the list with its rows showing, and
    leaving the list and opening it again shows them too
"""

from __future__ import annotations

import pytest

from helix.app import HelixApp

_SIZES = ["480x320", "800x480", "1024x600", "1280x720"]

_VIEW_ALL_NAME = "btn_view_full_history"
_VIEW_ALL = "View Full History control"


def _open_dashboard(app: HelixApp) -> None:
    app.wait_for("nav_buttons_enabled", 1, timeout=30)
    app.navigate("advanced")
    app.wait_idle()
    app.click("row_print_history")
    app.wait_idle()
    assert app.current().get("overlays", [])[-1] == "history_dashboard_panel", (
        "row_print_history did not open the history dashboard")


def _view_all_button(app: HelixApp) -> dict:
    """The dashboard's View Full History button, located by widget name."""
    return app.widget(_VIEW_ALL_NAME)


def _open_full_list(app: HelixApp, width: int, height: int) -> None:
    btn = _view_all_button(app)
    assert btn["hidden"] is False
    assert btn["x"] >= 0 and btn["x"] + btn["w"] <= width, (
        f"{_VIEW_ALL} spans x {btn['x']}..{btn['x'] + btn['w']} on a {width}px screen")
    assert btn["y"] >= 0 and btn["y"] + btn["h"] <= height, (
        f"{_VIEW_ALL} spans y {btn['y']}..{btn['y'] + btn['h']} on a {height}px screen: "
        "the user has to scroll to find it")
    # A real pointer tap, so a button under another widget or off screen fails.
    app.ctl("tap", btn["x"] + btn["w"] // 2, btn["y"] + btn["h"] // 2)
    app.wait_idle()
    assert app.current().get("overlays", [])[-1] == "history_list_panel", (
        f"tapping {_VIEW_ALL} did not open the full history list")


def _visible_rows(app: HelixApp) -> int:
    widgets = app.geom("list_rows", 1)["widgets"]
    return sum(1 for w in widgets if w["name"] == "history_row" and not w["hidden"])


@pytest.mark.parametrize("size", _SIZES)
def test_view_full_history_is_on_screen(size, boot_app):
    width, height = (int(v) for v in size.split("x"))
    app = boot_app(size)
    _open_dashboard(app)
    _open_full_list(app, width, height)


def test_back_from_detail_shows_the_list(boot_app):
    app = boot_app("800x480")
    _open_dashboard(app)
    _open_full_list(app, 800, 480)
    rows_before = _visible_rows(app)
    assert rows_before > 0, "the mock history list opened with no rows"

    app.click("history_row[0]")
    app.wait_idle()
    assert app.current().get("overlays", [])[-1] == "history_detail_overlay"

    app.go_back()
    app.wait_idle()
    assert app.current().get("overlays", [])[-1] == "history_list_panel"
    assert _visible_rows(app) == rows_before, "Back from the detail left the history list blank"

    # Back again to the dashboard, then into the list afresh.
    app.go_back()
    app.wait_idle()
    assert app.current().get("overlays", [])[-1] == "history_dashboard_panel"
    _open_full_list(app, 800, 480)
    assert _visible_rows(app) == rows_before
