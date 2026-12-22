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

@test "accepts the same name in the two branches of <if>/<else>" {
    # Only one branch is ever materialized, so the pair cannot coexist.
    run_gate if_else '<?xml version="1.0"?>
<component>
  <view name="panel" extends="lv_obj">
    <if cond="palette eq 1">
      <lv_obj name="swatches" flex_flow="row"/>
      <else/>
      <lv_obj name="swatches" flex_flow="column"/>
    </if>
  </view>
</component>'
    [ "$status" -eq 0 ]
}

@test "accepts a <repeat> body whose name carries the loop index" {
    run_gate repeat_indexed '<?xml version="1.0"?>
<component>
  <view name="panel" extends="lv_obj">
    <lv_obj name="rows">
      <repeat count="macro_row_count">
        <ui_card name="slot_${i}"/>
      </repeat>
    </lv_obj>
  </view>
</component>'
    [ "$status" -eq 0 ]
}

@test "accepts style declarations and applications sharing a name" {
    # <style> and <bind_style*> name a STYLE, not a widget — a different
    # namespace, and one that is meant to be referenced repeatedly.
    run_gate styles '<?xml version="1.0"?>
<component>
  <styles>
    <style name="card_style" bg_color="#card_bg"/>
  </styles>
  <view name="panel" extends="lv_obj">
    <lv_obj name="a">
      <style name="card_style"/>
      <bind_style name="card_style" subject="is_active" ref_value="1"/>
    </lv_obj>
    <lv_obj name="b">
      <style name="card_style"/>
      <bind_style_if_eq name="card_style" subject="is_active" ref_value="1"/>
    </lv_obj>
  </view>
</component>'
    [ "$status" -eq 0 ]
}

@test "accepts param-interpolated names, which resolve per instantiation" {
    run_gate dollar_param '<?xml version="1.0"?>
<component>
  <view name="form_field" extends="lv_obj">
    <text_input name="$input_name"/>
    <status_pill name="$badge_name"/>
  </view>
</component>'
    [ "$status" -eq 0 ]
}

@test "accepts trailing-# names, which LVGL auto-indexes per sibling group" {
    run_gate auto_index '<?xml version="1.0"?>
<component>
  <view name="panel" extends="lv_obj">
    <lv_obj name="slot_#"/>
    <lv_obj name="slot_#"/>
  </view>
</component>'
    [ "$status" -eq 0 ]
}

# opt-out

# the real tree

# --staged-only content
#
# --staged-only picks its file SET from `git diff --cached`, but must read
# each file's STAGED content (the index blob), not the working tree. Stage a
# violation and then revert the working file to something clean, and a gate
# that reads the working tree reports nothing while the bad blob commits.

GATE_ABS="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)/scripts/check_duplicate_xml_names.py"

setup_tmp_repo() {
    TMP_REPO="$(mktemp -d "${BATS_TEST_TMPDIR:-${BATS_TMPDIR:-/tmp}}/dup-names-XXXXXX")"
    cd "$TMP_REPO" || return 1
    git init -q
    git config user.email "test@example.com"
    git config user.name "Test"
    mkdir -p ui_xml
    printf '<component><view>\n  <lv_label name="a"/>\n</view></component>\n' > ui_xml/base.xml
    git add -A && git commit -qm base
}

