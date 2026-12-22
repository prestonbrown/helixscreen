# SPDX-License-Identifier: GPL-3.0-or-later

"""Reading label text — the most common assertion in any UI test."""

import pytest

from helix.app import HelixCtlError


def test_text_matches_a_subject_we_set(helix_app):
    # Content correctness, not just "returned some string": drive a
    # subject-bound label to a value we control, then confirm `text` reports
    # exactly that value back. A `text` that returned the widget's name, or
    # any other plausible-but-wrong string, would still pass every other test
    # in this file — only this one proves the read path end-to-end.
    #
    # `about_copyright` (Settings > Help & About > About) is set once at overlay
    # construction and never touched again by any background system, so
    # there is nothing racing our write.
    helix_app.navigate("settings")
    helix_app.wait_idle()
    helix_app.click("row_help")
    helix_app.wait_idle()
    helix_app.click("row_about")
    helix_app.wait_idle()
    try:
        probe = "helixctl-text-probe-12345"
        helix_app.set("about_copyright", probe)
        assert helix_app.text("copyright_text") == probe
    finally:
        # Restore navigation state for later tests sharing this session-scoped
        # app: set_active() preserves overlays across a base-panel switch, so
        # leaving these two open would leak into whatever test runs next.
        helix_app.go_back()  # pop about_settings_overlay
        helix_app.go_back()  # pop settings_help_overlay


# Home-panel widgets that render no text at all, and cannot acquire a
# descended label without being redesigned: `temp_graph` plots its series onto
# a canvas, `ams_bars_container` draws filled bars, and a `divider_horizontal`
# is a bare rule with no children. Several are listed because the anchor has to
# survive a home-layout change — the widget this test used to key on lived
# inside the idle print card, and vanished the moment that card was replaced.
#
# Leaf-ness cannot be derived from the `ls` listing instead: the walk emits only
# *named* widgets while still recursing through unnamed ones, so a widget with
# no listed children (`temp_text_label`, `idle_data_col`) can still own an
# unnamed label and report its text.
_NO_TEXT_HOME_ANCHORS = ("temp_graph", "ams_bars_container")


