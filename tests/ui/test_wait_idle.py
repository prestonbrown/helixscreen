# SPDX-License-Identifier: GPL-3.0-or-later

"""wait_idle must actually gate on async work, not just return immediately."""

import re

import pytest

from helix.app import HelixCtlError


def test_wait_idle_after_navigation_makes_the_panel_queryable(helix_app):
    # Without wait_idle this is the classic race: navigate returns as soon as
    # the panel is created, before its subjects populate.
    helix_app.navigate("controls")
    helix_app.wait_idle()
    listing = helix_app.ls()
    names = {w["name"] for w in listing["widgets"] if w.get("name")}
    assert "btn_motion" in names


def test_wait_idle_reports_which_counter_was_busy_on_timeout(helix_app):
    # timeout=0.0 always raises, so what is checked is a real nonzero reading.
    # The http_busy scenario holds HttpExecutor busy for 2s, long enough to read
    # it under load without a race.
    counter_pattern = re.compile(r"http=[1-9]\d*")
    try:
        helix_app.ctl("scenario", "http_busy")
        with pytest.raises(HelixCtlError) as exc:
            helix_app.wait_idle(timeout=0.0)
        message = exc.value.message
        assert counter_pattern.search(message), (
            f"wait_idle did not report a genuinely nonzero http counter "
            f"(message: {message!r}) — either the http_busy scenario didn't "
            "submit its job, or counter reporting regressed to always "
            "showing zero"
        )
    finally:
        # The instance is shared: wait the 2s job out before the next test.
        helix_app.wait_idle(timeout=5.0)


