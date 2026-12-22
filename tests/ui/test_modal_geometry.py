# SPDX-License-Identifier: GPL-3.0-or-later

"""Modal height budgets, measured through `ctl geom` (absolute screen coords).

Klipper shutdown reasons can be any length: the recovery card and the AMS error
card stay on screen with their last buttons inside them (#1277).
"""

from __future__ import annotations

import pytest

from helix.app import HelixCtlError

# Fills recovery_message_buf_[512] without truncation; a much shorter string fits
# the 480x272 container without scrolling.
_LONG_REASON = (
    "Internal error during ready callback: No active exception to reraise. "
    "MCU shutdown: Timer too close. This often indicates the host computer is "
    "overloaded. Check for other processes consuming CPU. Once the underlying "
    "issue is corrected, use the FIRMWARE_RESTART command to reset the firmware, "
    "reload the config and restart the host software. Check the host for CPU "
    "contention from other services, verify no USB device is resetting, and "
    "review klippy.log around the shutdown timestamp for the first error."
)
assert 480 <= len(_LONG_REASON) <= 511, (
    f"message must fill the 512-byte subject buffer without being truncated "
    f"mid-test; got {len(_LONG_REASON)}")

# `set_text` writes past the subject buffer, which pegs the scroll container at
# its cap at every size.
_WORST_REASON = "MCU shutdown: Timer too close. " * 56
assert len(_WORST_REASON) >= 1500, (
    f"worst-case message must overflow the tallest content cap once wrapped; "
    f"got {len(_WORST_REASON)}")

# 480x272 is the smallest panel we ship (Qidi Q2, AD5M); 480x320 the next
# (SonicPad). The other two cover the breakpoints where #dialog_content_max
# steps up.
_SIZES = ["480x272", "480x320", "800x480", "1024x600"]


# 480x272 is the smallest panel we ship, 480x320 the next; the other two are
# where #dialog_content_max steps up.
_SIZES = ["480x272", "480x320", "800x480", "1024x600"]


@pytest.mark.parametrize("size", _SIZES)
def test_recovery_card_fits(size, boot_app):
    app = boot_app(size)
    # An error state raises the unified recovery dialog.
    app.ctl("scenario", "error")
    app.wait_idle()
    app.widget("klipper_recovery_card")
    app.set("recovery_message", _LONG_REASON)
    app.wait_idle()
    app.ctl("set_text", "recovery_message", _WORST_REASON)
    app.wait_idle()

    screen_h = int(size.split("x")[1])
    card = app.widget("klipper_recovery_card")
    bottom = card["y"] + card["h"]
    assert card["y"] >= 0 and bottom <= screen_h, (
        f"{size}: card {card['y']}..{bottom} outside 0..{screen_h}")
    # One cap for every card, 85% of the screen; LVGL floors the percentage.
    assert card["h"] <= screen_h * 85 // 100, f"{size}: card is {card['h']}px, over the 85% cap"
    # The card does not scroll, so anything past its edge is unreachable.
    row = app.widget("recovery_restart_actions")
    assert row["y"] + row["h"] <= bottom, f"{size}: restart row {row} runs past card {card}"
    # The close X is the only exit when the restart row is hidden.
    close = app.widget("recovery_dismiss_btn")
    assert close["y"] >= card["y"] and close["x"] + close["w"] <= card["x"] + card["w"], (
        f"{size}: close X {close} leaves card {card}")
    scroll = app.widget("recovery_message_scroll")
    assert scroll["scrollable"] is True
    assert scroll["scroll"]["bottom"] + scroll["scroll"]["top"] > 0, (
        f"{size}: the message is truncated, not scrollable: {scroll}")


# ============================================================================
# AMS loading-error modal
#
# The AFC position diagram sits outside the scrollable text area, so it counts
# against the card's fixed height budget. The AMS panel is reached from the
# filament panel's spool card, and the modal is raised by ams_action = ERROR.
# ============================================================================

_AMS_ACTION_ERROR = 9  # AmsAction::ERROR, ams_types.h

# <fault_path> binds `hidden` to this, so setting it shows the diagram without a
# backend that produces the matching fault text.
_AFC_SEGMENT_VISIBLE = 2


def test_ams_error_modal_fits_with_the_fault_diagram(boot_app):
    app = boot_app("480x272", HELIX_MOCK_AMS="afc")
    app.wait_for("nav_buttons_enabled", 1, timeout=30)
    app.navigate("filament")
    app.wait_idle()
    app.click("ams_manage_row")
    app.wait_idle()
    assert "ams_panel" in app.current().get("overlays", []), (
        "tapping the spool card's AMS row did not open the AMS panel")

    # The mock pushes its own state back within ~400ms and the panel then
    # dismisses the modal: set, freeze, confirm, retry.
    for _ in range(5):
        app.set("ams_action", _AMS_ACTION_ERROR)
        app.freeze()
        try:
            app.widget("ams_loading_error_modal")
            break
        except (AssertionError, HelixCtlError):
            app.unfreeze()
    else:
        pytest.fail("could not pin the AMS loading-error modal open")

    # The mock's fault text is too short to press on the height budget.
    app.ctl("set_text", "error_message", _LONG_REASON)
    app.wait_idle()
    app.set("fault_path_segment", _AFC_SEGMENT_VISIBLE)
    app.wait_idle()

    diagram = app.widget("fault_path")
    card = app.widget("ams_loading_error_modal")
    primary = app.widget("btn_primary")
    bottom = card["y"] + card["h"]
    assert card["y"] >= 0 and bottom <= 272, f"card {card['y']}..{bottom} outside 0..272"
    # The button row is the last child, so a card at its cap clips it first.
    assert primary["y"] + primary["h"] <= bottom, (
        f"Retry {primary} runs past card {card} (diagram h={diagram['h']})")
