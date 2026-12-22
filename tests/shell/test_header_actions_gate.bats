#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# header-actions (scripts/check_xml_rules.py): a header's actions slot holds
# header_action and nothing else, and a header_action leaves its look to the component.

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    ROOT="${BATS_TEST_TMPDIR}/tree"
    mkdir -p "$ROOT/ui_xml/components"
}

screen() {
    printf '%s\n' "<component><view name=\"screen\" extends=\"lv_obj\">" \
        "  <header_bar title=\"T\"><header_bar-actions>" \
        "$1" \
        "  </header_bar-actions></header_bar>" \
        "</view></component>" > "$ROOT/ui_xml/${2:-screen}.xml"
}

@test "the gate passes header_actions with bindings, and a binding on the slot itself" {
    screen '<bind_flag_if cond="ui_breakpoint lt 2" flag="hidden"/>
      <header_action name="btn_save" text="Save" role="primary" callback="on_save">
        <bind_state_if_eq subject="dirty" state="disabled" ref_value="0"/>
      </header_action>
      <header_action name="btn_more" icon="dots_vertical">
        <event_cb trigger="clicked" callback="on_more"/>
      </header_action>'
    run python3 scripts/check_xml_rules.py --rule header-actions --root "$ROOT"
    [ "$status" -eq 0 ] || fail "$output"
    [[ "$output" != *warning* ]] || fail "$output"
}

@test "the gate fires on every wrong header shape and names it" {
    screen '<header_action name="btn_dead" icon="refresh"/>
      <header_action name="btn_twice" icon="cog" callback="on_cog">
        <event_cb trigger="clicked" callback="on_cog"/>
      </header_action>
      <ui_button name="btn_refresh" icon="refresh"/>
      <header_action name="btn_a" text="A" height="40" callback="a"/>
      <header_action name="btn_b" text="B" role="secondary" callback="b"/>
      <header_action name="btn_c" collapse="sometimes" callback="c"/>'
    printf '%s\n' '<component><view extends="overlay_panel"><overlay_panel-actions>' \
        '<lv_obj name="row"><header_action icon="plus" callback="x"/></lv_obj>' \
        '</overlay_panel-actions></view></component>' > "$ROOT/ui_xml/components/editor.xml"
    printf '%s\n' '<component><view extends="lv_obj">' \
        '<header_action name="btn_gear" icon="settings" callback="g"><lv_label text="x"/></header_action>' \
        '</view></component>' > "$ROOT/ui_xml/custom_header.xml"
    run python3 scripts/check_xml_rules.py --rule header-actions --root "$ROOT"
    [ "$status" -eq 1 ]
    local want
    for want in "btn_dead has no callback= and no event_cb child" \
        "warning: ui_xml/screen.xml:4: header_action btn_twice has both" \
        "<ui_button> in <header_bar-actions>" \
        "ui_xml/components/editor.xml:2: <lv_obj> in <overlay_panel-actions>" \
        "btn_a sets height=" 'btn_b role="secondary"' 'btn_c collapse="sometimes"' \
        "btn_c has neither icon nor text" "<lv_label> inside <header_action>"; do
        contains "$want" "$output" || { echo "not reported: $want"; echo "$output"; return 1; }
    done
}
