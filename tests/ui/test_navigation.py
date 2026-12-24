# SPDX-License-Identifier: GPL-3.0-or-later

"""Navigation smoke tests — the automated replacement for test-navigation.sh."""

def test_walk_the_base_panels(helix_app):
    panels = helix_app.ctl("list_panels")["panels"]
    assert "print-select" in panels, f"print-select missing from {panels}"
    # Each switch is showing by the time the command returns.
    for panel in ("home", "controls", "settings"):
        helix_app.navigate(panel)
        assert helix_app.current()["panel"] == panel, f"navigate {panel}"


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
    # A finger on the navbar clears the overlay stack; navigate does the same.
    helix_app.navigate("controls")
    helix_app.click("btn_motion")
    helix_app.wait_idle()
    assert helix_app.current()["overlays"], "setup failed — no overlay pushed"

    result = helix_app.navigate("settings")
    assert result["switched"] is True

    state = helix_app.current()
    assert state["panel"] == "settings"
    assert state["overlays"] == [], "navigate left the overlay stack standing"
