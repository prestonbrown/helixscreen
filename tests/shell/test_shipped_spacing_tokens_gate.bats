#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for the shipped-spacing-tokens rule of scripts/check_xml_rules.py,
# the gate on spacing tokens that shipping code reads and a release does not carry.

load helpers

GATE="scripts/check_xml_rules.py --rule shipped-spacing-tokens"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE="${BATS_TEST_TMPDIR:-$(mktemp -d)}/shipped_tokens"
    mkdir -p "$FIXTURE/ui_xml" "$FIXTURE/src" "$FIXTURE/mk"
    printf 'DEV_PANEL_XML := step_test_panel.xml test_panel.xml\n' > "$FIXTURE/mk/cross.mk"
}

# Write $2 into $FIXTURE/ui_xml/$1.xml.
xml() {
    printf '%s\n' "$2" > "$FIXTURE/ui_xml/$1.xml"
}

# Write $2 into $FIXTURE/src/$1.cpp.
cpp() {
    printf '%s\n' "$2" > "$FIXTURE/src/$1.cpp"
}

run_gate() {
    run python3 $GATE --ui-xml "$FIXTURE/ui_xml" --src "$FIXTURE/src" \
        --cross-mk "$FIXTURE/mk/cross.mk"
}

@test "flags a triplet declared only in a dev-only panel" {
    xml step_test_panel '<component>
  <consts>
    <px name="step_indicator_small" value="16"/>
    <px name="step_indicator_medium" value="20"/>
    <px name="step_indicator_large" value="24"/>
  </consts>
</component>'
    cpp widget 'int32_t s = theme_manager_get_spacing("step_indicator");'
    run_gate
    [ "$status" -eq 1 ]
    contains "step_indicator_small" "$output"
    [[ "$output" == *"step_test_panel.xml"* ]]
}

@test "refuses to pass when DEV_PANEL_XML cannot be read" {
    # A gate that finds no dev panels would report every tree clean.
    printf 'RELEASE_DIR := build/release\n' > "$FIXTURE/mk/cross.mk"
    run_gate
    [ "$status" -eq 1 ]
    [[ "$output" == *"DEV_PANEL_XML"* ]]
}
