#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the overlay-width rule of scripts/check_xml_rules.py.
#
# The gate exists because the two overlay widths encode destination-vs-transient
# layer, and which one an overlay gets depends on how the user reached it. The
# same fan_control_overlay is a transient layer from Controls and a drill-down
# from Settings > Fans, so no static XML attribute is correct for it. Authors
# picking a constant by hand left 20 panels gapped and 36 full with no rule, and
# made console_settings_overlay render wider than the console_panel it was
# pushed from (#1178).
#
# These tests pin both halves of the contract. The silent cases matter as much
# as the loud ones: hand-rolled overlay roots legitimately name the transient
# constant, and widget_catalog_overlay legitimately sets width="70%". A gate
# that fired on those would be noise on every XML commit and get switched off.

load helpers

GATE="scripts/check_xml_rules.py --rule overlay-width"
GATE_ABS="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)/scripts/check_xml_rules.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/overlay_width"
    mkdir -p "$FIXTURE_DIR"
}

# row STATUS VIEW_XML [EXPECTED]: run the rule over one component.
row() {
    printf '<component>\n%b\n</component>\n' "$2" > "$FIXTURE_DIR/x.xml"
    run python3 $GATE "$FIXTURE_DIR/x.xml"
    [ "$status" -eq "$1" ] && [[ "$output" == *"${3-}"* ]] \
        || { echo "row '$2': status $status, want $1 ${3-}: $output"; return 1; }
}

@test "flags a hand-picked width class, and not custom or inner widths" {
    local panel='<view name="x" extends="overlay_panel"' dest='width="#overlay_width_destination"'
    row 1 "$panel $dest/>" overlay_width_destination
    row 1 "$panel width=\"#overlay_width_transient\"/>" "hand-picks a navigation width class"
    row 1 "<view name=\"x\" extends=\"lv_obj\" $dest align=\"right_mid\"/>"
    row 1 "$panel\n      $dest\n      title=\"X\"/>"

    row 0 "$panel title=\"X\"/>"
    # A hand-rolled root measures its own layout before the push, so it needs a width.
    row 0 '<view name="x" extends="lv_obj" width="#overlay_width_transient" height="100%"/>'
    row 0 "$panel width=\"70%\"/>"
    row 0 "$panel>\n<lv_obj name=\"overlay_content\" width=\"100%\"/>\n</view>"
}

@test "a whole-tree run from a root under .worktrees/ scans it; a nested .worktrees/ is not" {
    local root bad='<component>
  <view name="x" extends="overlay_panel" width="#overlay_width_destination" title="X"/>
</component>'
    root="$(make_worktree_root)"
    printf '%s\n' "$bad" > "$root/ui_xml/own_overlay.xml"
    mkdir -p "$root/ui_xml/.worktrees/other"
    printf '%s\n' "$bad" > "$root/ui_xml/.worktrees/other/peer_overlay.xml"
    run bash -c 'cd "$1" && python3 "$2" --rule overlay-width' _ "$root" "$GATE_ABS"
    [ "$status" -eq 1 ]
    contains "ui_xml/own_overlay.xml" "$output"
    lacks "peer_overlay.xml" "$output"
}
