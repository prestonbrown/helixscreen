# SPDX-License-Identifier: GPL-3.0-or-later

"""`state <target>` — reading a widget's LVGL states and flags.

Motivated by verification that a `disabled=` subject binding really put a
switch into LV_STATE_DISABLED: `click` reports what it toggled but nothing
could prove the switch would refuse a real tap. Hidden widgets stay
resolvable by name (only `ls` filters them), so bind_flag_if contracts are
assertable here too.
"""

def test_row_state_finds_its_switch_and_follows_the_subject(helix_app):
    helix_app.navigate("settings")
    helix_app.wait_idle()
    helix_app.click("row_appearance")
    helix_app.wait_idle()
    before = toggle = None
    try:
        # `state <row>` reports on the switch inside it.
        s = helix_app.state("row_widget_labels")
        assert s.get("descended_to", "").endswith("/toggle"), s
        row = next(w for w in helix_app.ls()["widgets"] if w.get("name") == "row_widget_labels")
        toggle = row["path"] + "/toggle"
        before = helix_app.state(toggle)["checked"]
        helix_app.set("show_widget_labels", 0 if before else 1)
        helix_app.wait_idle()
        assert helix_app.state(toggle)["checked"] == (not before), (
            "the switch did not follow its subject")
    finally:
        if before is not None:
            helix_app.set("show_widget_labels", 1 if before else 0)
        helix_app.go_back()


def test_hidden_widget_is_still_resolvable_and_reports_the_flag(helix_app):
    # The AMS Management overlay builds every row and hides the ones the
    # backend does not support. The default mock is a Happy Hare persona,
    # whose bypass is physical, so the always-show-bypass-spool row (virtual
    # bypass only) exists but is hidden. `ls` will not list it: resolving it
    # by name and reading flags.hidden is the point.
    helix_app.navigate("settings")
    helix_app.wait_idle()
    helix_app.click("row_printing")
    helix_app.wait_idle()
    helix_app.click("row_ams_settings")
    helix_app.wait_idle()
    try:
        s = helix_app.state("row_ams_always_show_bypass_spool")
        hidden = s.get("target", s)["flags"]["hidden"]
        assert hidden is True, (
            "always-show-bypass-spool row visible on a physical-bypass backend: "
            "either the anchor became wrong (pick another gated row) or the "
            "hide binding broke")
    finally:
        helix_app.go_back()
        helix_app.go_back()


