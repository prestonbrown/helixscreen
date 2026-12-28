#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for the responsive-token-scope rule of scripts/check_xml_rules.py,
# the responsive-token location gate.

load helpers

GATE="scripts/check_xml_rules.py --rule responsive-token-scope"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/token_scope"
    mkdir -p "$FIXTURE_DIR"
}

# row STATUS SUBDIR/NAME BODY [EXPECTED]: run the rule over ui_xml/SUBDIR/NAME.xml.
row() {
    local file="$FIXTURE_DIR/ui_xml/$2.xml"
    mkdir -p "${file%/*}"
    printf '<component>\n%b\n</component>\n' "$3" > "$file"
    run python3 $GATE "$file"
    [ "$status" -eq "$1" ] && [[ "$output" == *"${4-}"* ]] \
        || { echo "row $2 '$3': status $status, want $1 ${4-}: $output"; return 1; }
}

@test "flags a responsive token declared below the top level of ui_xml/" {
    local suffix
    row 1 components/card '<consts>\n<px name="card_gutter_small" value="8"/>\n</consts>' "card.xml:3"
    contains "card_gutter_small" "$output"
    contains "globals.xml" "$output"
    contains "top-level" "$output"
    row 1 portrait/navigation_bar '<consts>\n<string name="nav_label_medium" value="Print"/>\n</consts>' nav_label_medium
    row 1 components/nested/widget '<consts>\n<px name="widget_pad_large" value="16"/>\n</consts>' widget_pad_large
    for suffix in micro tiny small medium large xlarge xxlarge; do
        row 1 "micro/tok_$suffix" "<consts>\n<px name=\"thing_$suffix\" value=\"4\"/>\n</consts>" "thing_$suffix"
    done
}
