# SPDX-License-Identifier: GPL-3.0-or-later

"""The AMS sidebar's status line on a 480x272 screen, where the Bypass toggle
rides inline beside the status text.

The column there is about 130px wide. Pinned:

  - a short word ("Idle") keeps the toggle beside it on one line
  - a word too wide to share the line stays whole on one line and the toggle
    drops below it, instead of the text being squeezed to a sliver and broken
    mid-word
  - a long message wraps at the line's width, grows tall enough to show every
    line, and keeps the toggle below it
"""

from __future__ import annotations

import pytest

from helix.app import HelixApp

# "Paused" in Russian: the longest single idle-state word the sidebar shows.
_LONG_WORD = "Приостановлено"
_LONG_MESSAGE = ("Lane 3 runout: filament sensor reports empty while the hub "
                 "still holds filament")


def _bottom(w: dict) -> int:
    return w["y"] + w["h"]


def _show_detail(app: HelixApp, text: str) -> tuple[dict, dict]:
    app.set("ams_action_detail", text)
    app.wait_idle()
    return app.widget("status_label"), app.widget("bypass_inline")


@pytest.fixture
def ams_app(boot_app):
    app = boot_app("480x272", HELIX_MOCK_AMS="afc", HELIX_AMS_GATES="4")
    app.wait_for("nav_buttons_enabled", 1, timeout=30)
    app.ctl("demo", "ams")
    app.wait_idle()
    app.freeze()
    return app


def test_status_word_never_breaks_beside_inline_bypass(ams_app):
    app = ams_app

    label, bypass = _show_detail(app, "Idle")
    assert bypass["hidden"] is False, "Bypass toggle is not inline at 480x272"
    line_h = label["h"]
    assert bypass["y"] < _bottom(label) and label["y"] < _bottom(bypass), (
        f"'Idle' {label} and the toggle {bypass} no longer share one line")

    label, bypass = _show_detail(app, _LONG_WORD)
    assert label["h"] == line_h, (
        f"'{_LONG_WORD}' is {label['h']}px tall, one line is {line_h}px: "
        "the word broke mid-word beside the toggle")
    assert bypass["y"] >= _bottom(label), (
        f"toggle at y={bypass['y']} overlaps the word ending at {_bottom(label)}")

    section = app.widget("status_section")
    label, bypass = _show_detail(app, _LONG_MESSAGE)
    assert label["w"] <= section["w"], (
        f"message is {label['w']}px wide in a {section['w']}px line")
    assert label["h"] > line_h, (
        f"message is {label['h']}px tall in a {label['w']}px line: it did not "
        "wrap, so every line past the first is clipped")
    assert bypass["y"] >= _bottom(label), (
        f"toggle at y={bypass['y']} overlaps the message ending at {_bottom(label)}")
