#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_panel_widget_scrollable.py - the panel-widget
# scroll-intent gate.

GATE="scripts/check_panel_widget_scrollable.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/pw_scrollable"
    mkdir -p "$FIXTURE_DIR"
}

# row STATUS NAME VIEW_ATTRS CHILDREN [EXPECTED]: run the gate over NAME.xml; the
# gate's scope is a filename glob.
row() {
    printf '<component>\n<view name="x" %b>\n%b\n</view>\n</component>\n' "$3" "$4" > "$FIXTURE_DIR/$2.xml"
    run python3 "$GATE" --list "$FIXTURE_DIR/$2.xml"
    [ "$status" -eq "$1" ] && [[ "$output" == *"${5-}"* ]] \
        || { echo "row $2 '$4': status $status, want $1 ${5-}: $output"; return 1; }
    rm "$FIXTURE_DIR/$2.xml"
}

@test "flags an lv_obj that does not declare scrollable" {
    local ok='extends="lv_obj" scrollable="false"'
    row 1 panel_widget_child "$ok" '<lv_obj name="card_idle" width="100%"/>' "panel_widget_child.xml:3"
    contains "❌" "$output"
    contains "scrollable" "$output"
    row 1 panel_widget_root 'extends="lv_obj"' '<lv_obj name="inner" scrollable="false"/>' "[root]"
    lacks "[child]" "$output"
    row 1 panel_widget_wrapped "$ok" '<lv_obj name="w"\n        width="100%"\n        style_pad_all="0">\n<text_body text="hi"/>\n</lv_obj>'
    printf '<component>\n<view name="x" %s>\n<lv_obj/>\n<lv_obj/>\n</view>\n</component>\n' "$ok" > "$FIXTURE_DIR/panel_widget_two.xml"
    run python3 "$GATE" --summary "$FIXTURE_DIR/panel_widget_two.xml"
    [[ "$output" == *"TOTAL"*"2"* ]] || fail "not counted twice: $output"
}

@test "quiet on a declared value, ui_card roots, other widgets and out-of-scope files" {
    local ok='extends="lv_obj" scrollable="false"'
    row 0 panel_widget_false "$ok" '<lv_obj name="card" scrollable="false"/>'
    row 0 panel_widget_true 'extends="lv_obj" scrollable="true"' '<lv_obj name="jobs" scrollable="true" scroll_dir="ver"/>'
    # ui_card's create handler clears the flag, so its roots are already safe.
    row 0 panel_widget_card 'extends="ui_card"' '<text_body text="hi"/>'
    grep -q "lv_obj_set_scrollable(obj, false)" src/ui/components/ui_card.cpp
    row 0 some_other_component 'extends="lv_obj"' '<lv_obj name="undeclared"/>'
    row 0 panel_widget_others "$ok" '<ui_card>\n<lv_button/>\n<text_body text="hi"/>\n<lv_image src="x"/>\n</ui_card>'
    row 0 panel_widget_commented "$ok" '<!-- <lv_obj name="old_card"/> -->'
    row 0 panel_widget_quoted "$ok" '<lv_obj bind_text="a > b" scrollable="false"/>'
    row 0 panel_widget_noextends '' '<lv_obj scrollable="false"/>'
}

GATE_ABS="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)/scripts/check_panel_widget_scrollable.py"

# A declared (passing) panel widget, and the same widget with the attribute
# dropped. The gate's scope is a path + filename glob, so the fixtures have to
# live at ui_xml/components/panel_widget_*.xml inside the throwaway repo.
CLEAN_XML='<component>
  <view name="panel_widget_x" extends="lv_obj" scrollable="false">
    <lv_obj name="card" width="100%" scrollable="false"/>
  </view>
</component>'

DIRTY_XML='<component>
  <view name="panel_widget_x" extends="lv_obj" scrollable="false">
    <lv_obj name="card" width="100%"/>
  </view>
</component>'

# Throwaway git repo with a clean committed baseline. NEVER the real repo: a
# concurrent session owns the real index.
setup_tmp_repo() {
    TMP_REPO="$(mktemp -d "${BATS_TEST_TMPDIR:-${BATS_TMPDIR:-/tmp}}/pw-scroll-XXXXXX")"
    cd "$TMP_REPO" || return 1
    git init -q
    git config user.email "test@example.com"
    git config user.name "Test"
    mkdir -p ui_xml/components
    printf '%s\n' "$CLEAN_XML" > ui_xml/components/panel_widget_base.xml
    git add ui_xml/components/panel_widget_base.xml
    git commit -qm base
}

@test "--staged-only still counts the UNTOUCHED rest of the tree" {
    setup_tmp_repo
    printf '%s\n' "$DIRTY_XML" > ui_xml/components/panel_widget_old.xml
    git add ui_xml/components/panel_widget_old.xml
    git commit -qm old
    printf '%s\n' "$CLEAN_XML" > ui_xml/components/panel_widget_new.xml
    git add ui_xml/components/panel_widget_new.xml
    run python3 "$GATE_ABS" --staged-only --list
    [ "$status" -eq 1 ]
    contains "panel_widget_old.xml" "$output"
    [[ "$output" == *"TOTAL"*"1"* ]]
}
