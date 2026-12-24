#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the icon-names rule of scripts/check_xml_rules.py: an unknown
# <icon src> name renders a broken-image glyph with no build error. A $param or
# #const is not judged.

GATE="scripts/check_xml_rules.py --rule icon-names"

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE="${BATS_TEST_TMPDIR:-$(mktemp -d)}/icon_names"
    mkdir -p "$FIXTURE/ui_xml" "$FIXTURE/include"
    cat > "$FIXTURE/include/ui_icon_codepoints.h" <<'HDR'
static const IconEntry kIconMap[] = {
    {"alert",        "\xF3\xB0\x80\xA6"},
    {"check_circle", "\xF3\xB0\x97\xA1"},
    {"info",         "\xF3\xB0\x8B\xBC"},
};
HDR
}

# Write $2 to ui_xml/$1.xml in the fixture tree, then run the gate over it.
write_xml() {
    printf '%s\n' "$2" > "$FIXTURE/ui_xml/$1.xml"
}

run_gate() {
    run python3 $GATE --root "$FIXTURE"
}

@test "flags an unregistered name at a direct site, a <prop> default and an instance site" {
    write_xml widget '<component>
  <api><prop name="src" type="string" default="not_an_icon"/></api>
  <view><icon src="$src"/></view>
</component>'
    write_xml page '<component><view><widget src="bogus_name"/><icon src="alert_triangle"/></view></component>'
    run_gate
    [ "$status" -eq 1 ] || fail "expected exit 1, got $status: $output"
    contains "not_an_icon" "$output"
    contains "bogus_name" "$output"
    contains "alert_triangle" "$output"
    contains "page.xml" "$output"

    rm "$FIXTURE"/ui_xml/*.xml
    write_xml panel '<component><view><icon src="alert"/><icon src="info"/></view></component>'
    run_gate
    [ "$status" -eq 0 ] || fail "$output"
}

# An empty scan means the matcher drifted, so it is an error rather than a pass.

@test "fails with exit 2 when the scan matches nothing at all" {
    write_xml panel '<component><view><lv_label text="no icons here"/></view></component>'
    run_gate
    [ "$status" -eq 2 ] || fail "empty corpus must exit 2, not $status: $output"
    echo "$output" | grep -q "no longer matches" || fail "did not explain the drift: $output"
}
