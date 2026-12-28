#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_duplicate_xml_names.py: lv_obj_find_by_name()
# returns the first match silently, so a second element with the name is never
# configured (#1136).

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
