# SPDX-License-Identifier: GPL-3.0-or-later

"""Navigation smoke tests — the automated replacement for test-navigation.sh."""

import pytest


def test_lists_the_expected_base_panels(helix_app):
    panels = helix_app.ctl("list_panels")["panels"]
    # list_panels returns the fixed PanelId set; these four are load-bearing
    # enough that losing one is a regression worth failing on.
    for expected in ("home", "controls", "settings", "print-select"):
        assert expected in panels, f"{expected} missing from {panels}"


@pytest.mark.parametrize("panel", ["home", "controls", "settings"])
def test_navigate_to_each_base_panel(helix_app, panel):
    helix_app.navigate(panel)
    assert helix_app.current()["panel"] == panel


def test_descend_into_an_overlay_and_back(helix_app):
    helix_app.navigate("controls")
    helix_app.click("btn_motion")
    after_click = helix_app.current()
    assert after_click["overlays"], "clicking btn_motion pushed no overlay"

    helix_app.go_back()
    assert helix_app.current()["overlays"] == []


def test_bed_mesh_panel_opens_on_the_apps_printer(helix_app):
    # Only a panel holding the app's Moonraker API can fill its profile list.
    helix_app.navigate("controls")
    helix_app.click("btn_bed_mesh")
    helix_app.wait_idle()
    assert helix_app.get("bed_mesh_profile_0_name")["value"]


def test_navigate_pops_an_open_overlay_stack(helix_app):
    # navigate used to call set_active(), which deliberately preserves the
    # overlay stack so the base panel can be swapped underneath an open
    # overlay. Driving it that way left the overlay and its opaque snapshot
    # backdrop covering the screen while reporting a successful navigation, so
    # every screenshot afterwards came back byte-identical. A finger on the
    # navbar clears the stack; navigate must do the same.
    helix_app.navigate("controls")
    helix_app.click("btn_motion")
    helix_app.wait_idle()
    assert helix_app.current()["overlays"], "setup failed — no overlay pushed"

    result = helix_app.navigate("settings")
    assert result["switched"] is True

    state = helix_app.current()
    assert state["panel"] == "settings"
    assert state["overlays"] == [], "navigate left the overlay stack standing"


def test_navigate_is_synchronous(helix_app):
    # The switch runs inline rather than queued, so the very next command sees
    # the new panel. A queued switch would make this race.
    helix_app.navigate("home")
    helix_app.navigate("controls")
    assert helix_app.current()["panel"] == "controls"


