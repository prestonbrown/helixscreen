#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the responsive-token-scope rule of scripts/check_xml_rules.py,
# the responsive-token location gate.
#
# Token discovery calls theme_manager_find_xml_files() with recursive=false,
# which skips subdirectories outright (src/ui/theme/theme_token_scan.cpp), so token
# auto-discovery reads only the top-level ui_xml/*.xml. A responsive token
# declared in ui_xml/components/ or anywhere else below the top level is never
# registered, and every `#token` referencing it
# silently resolves to nothing. No warning fires on either side (#1211).
#
# Recursing was the obvious fix and is the wrong one: discovery is last-wins by
# alphabetical order, so a portrait-only token would start shadowing its base
# token globally rather than only while that variant is active. Discovery stays
# top-level-only and this gate makes the constraint loud.
#
# These tests pin both halves. The silent half matters as much as the loud one:
# component-local <consts> that are NOT responsive are an established idiom in
# ui_xml/components/ (grid_gap, pin_dot_size, tray_default_height) and resolve
# fine through the component's own scope. A gate that fired on those would be
# noise on every component commit and would get switched off.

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

@test "quiet on top-level tokens, local consts, names, references and comments" {
    row 0 globals '<consts>\n<px name="space_lg_small" value="12"/>\n<px name="space_lg_large" value="20"/>\n</consts>'
    row 0 components/swatch '<consts>\n<px name="grid_gap" value="6"/>\n</consts>'
    row 0 components/nearmiss '<consts>\n<px name="smallish_pad" value="4"/>\n<px name="largest_gap" value="8"/>\n<px name="small_print_row" value="9"/>\n</consts>'
    row 0 micro/widgets '<view name="p" extends="lv_obj">\n<lv_label name="status_small"/>\n<text_small name="hint_large"/>\n</view>'
    row 0 portrait/consumer '<view name="p" extends="lv_obj" style_pad_all="#space_lg" height="#row_height_small"/>'
    row 0 components/commented '<consts>\n<!-- <px name="old_pad_small" value="4"/> -->\n<px name="pad" value="4"/>\n</consts>'
    row 0 components/api_prop '<api>\n<prop name="font_small" type="string"/>\n</api>'
}
