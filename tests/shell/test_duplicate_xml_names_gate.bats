#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_duplicate_xml_names.py — the duplicate widget
# `name=` gate.
#
# The gate exists because lv_obj_find_by_name() returns the FIRST depth-first
# match and warns about nothing (lib/lvgl/src/core/lv_obj_tree.c:631). Two
# elements sharing a name in one file means the second is built and then
# silently never configured. That was #1136: ams_panel.xml carried
# name="endless_arrows" twice.
#
# These tests pin both halves of the contract: the shape it must catch, and the
# idioms already all over ui_xml/ that it must stay quiet about. A gate that
# fires on <style>, on <if>/<else> branches, or on a `${i}`-indexed <repeat>
# body would be noise on every XML commit and would get switched off.

GATE="scripts/check_duplicate_xml_names.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/dup_names"
    mkdir -p "$FIXTURE_DIR"
}

# Write $2 into a fixture .xml and run the gate over that file alone.
run_gate() {
    local name="$1" body="$2"
    printf '%s\n' "$body" > "$FIXTURE_DIR/$name.xml"
    run python3 "$GATE" "$FIXTURE_DIR/$name.xml"
}

# the shape that actually breaks the UI

@test "flags the #1136 shape: one name on two elements" {
    run_gate endless_arrows '<?xml version="1.0"?>
<component>
  <view name="ams_panel" extends="lv_obj">
    <lv_obj name="left_column">
      <endless_spool_arrows name="endless_arrows" width="100%"/>
    </lv_obj>
    <lv_obj name="right_column">
      <endless_spool_arrows name="endless_arrows" width="50%"/>
    </lv_obj>
  </view>
</component>'
    [ "$status" -eq 1 ]
    contains 'endless_arrows' "$output"
    [[ "$output" == *'2 elements'* ]]
}

# idioms already in ui_xml/ that must stay silent

# Only one <if> branch is built, a <repeat> index or a trailing # tells siblings
# apart, $params resolve per instantiation, and <style> names a style.
@test "accepts repeated names that never collide at run time" {
    run_gate quiet '<?xml version="1.0"?>
<component>
  <styles>
    <style name="card_style" bg_color="#card_bg"/>
  </styles>
  <view name="panel" extends="lv_obj">
    <if cond="palette eq 1">
      <lv_obj name="swatches" flex_flow="row"/>
      <else/>
      <lv_obj name="swatches" flex_flow="column"/>
    </if>
    <lv_obj name="rows">
      <repeat count="macro_row_count">
        <ui_card name="slot_${i}"/>
      </repeat>
    </lv_obj>
    <lv_obj name="a">
      <style name="card_style"/>
      <bind_style name="card_style" subject="is_active" ref_value="1"/>
    </lv_obj>
    <lv_obj name="b">
      <style name="card_style"/>
      <bind_style_if_eq name="card_style" subject="is_active" ref_value="1"/>
    </lv_obj>
    <text_input name="$input_name"/>
    <status_pill name="$input_name"/>
    <lv_obj name="cell_#"/>
    <lv_obj name="cell_#"/>
  </view>
</component>'
    [ "$status" -eq 0 ] || fail "$output"
}
