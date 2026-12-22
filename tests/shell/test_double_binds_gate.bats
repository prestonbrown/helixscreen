#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for `scripts/scan_double_binds.py --check`, gated as qc_double_binds:
# tests/unit/double_bind_widgets.inc must be what ui_xml/ generates. A widget
# gaining a second binding, a hand edit of the table, and a regenerated but
# unstaged table each fail with the regenerate command; a regenerated commit
# and unstaged working-tree edits pass.

load helpers

REPO_ROOT="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)"
SCAN="$REPO_ROOT/scripts/scan_double_binds.py"
INC="tests/unit/double_bind_widgets.inc"

setup() {
    FIX="$BATS_TEST_TMPDIR/binds"
    mkdir -p "$FIX/ui_xml" "$FIX/tests/unit"
    cd "$FIX" || return 1
    git init -q .
    git config user.email t@example.com
    git config user.name tester
    cat > ui_xml/panel.xml <<'XML'
<component><view>
  <lv_button name="go_btn">
    <bind_state_if_eq subject="busy" state="disabled" ref_value="1"/>
    <bind_state_if_eq subject="offline" state="disabled" ref_value="1"/>
  </lv_button>
  <lv_button name="stop_btn">
    <bind_state_if_eq subject="busy" state="disabled" ref_value="0"/>
  </lv_button>
</view></component>
XML
    python3 "$SCAN" --emit-cpp >/dev/null
    git add -A
    git commit -qm base --no-verify
}

@test "a widget gaining a second binding without regenerating fails and names the command" {
    sed -i 's|<bind_state_if_eq subject="busy" state="disabled" ref_value="0"/>|&\n    <bind_state_if_eq subject="homing" state="disabled" ref_value="1"/>|' ui_xml/panel.xml
    git add ui_xml/panel.xml
    run python3 "$SCAN" --check --staged-only
    [ "$status" -eq 1 ]
    contains '+    {"panel", "stop_btn"' "$output"
    contains "scan_double_binds.py --emit-cpp" "$output"
}

