#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The table of scripts/check_xml_rules.py and its gate, qc_xml_rules
# (scripts/qc/xml_rules.sh): which rules a run selects, that a run opens each
# ui_xml file once, what a commit's gate reads, and what the gate
# prints and exits with. What each rule finds is pinned in its own file,
# tests/shell/test_<rule>_gate.bats.

load helpers

RULES=(header-actions overlay-width icon-names responsive-token-scope modal-chrome-budget shipped-spacing-tokens)
PASS_LINES=(
    "✅ Every header button is a header_action"
    "✅ No hand-picked overlay widths"
    "✅ Every icon name resolves to a registered codepoint"
    "✅ Responsive tokens are all top-level"
    "✅ Modal chrome budget: every pinned block is accounted for"
    "none declared only in dev-panel XML"
)

# A clean tree: ui_xml/panel.xml and every other input the six rules read.
clean_tree() {
    ROOT="$BATS_TEST_TMPDIR/tree"
    rm -rf "$ROOT"
    mkdir -p "$ROOT/ui_xml" "$ROOT/include" "$ROOT/mk" "$ROOT/src" "$ROOT/scripts"
    cat > "$ROOT/include/ui_icon_codepoints.h" <<'HDR'
static const IconEntry kIconMap[] = {
    {"alert",        "\xF3\xB0\x80\xA6"},
};
HDR
    printf 'DEV_PANEL_XML := dev_panel.xml\n' > "$ROOT/mk/cross.mk"
    printf '%s\n' '<component><view><icon src="alert"/></view></component>' > "$ROOT/ui_xml/panel.xml"
    printf '%s\n' '<component><consts><px name="gizmo_small" value="4"/></consts></component>' > "$ROOT/ui_xml/globals.xml"
    printf '%s\n' 'int32_t g = theme_manager_get_spacing("gizmo");' > "$ROOT/src/gizmo.cpp"
    # The gate runs `python3 scripts/check_xml_rules.py` from the tree it checks.
    cp "$REPO/scripts/check_xml_rules.py" "$ROOT/scripts/"
}

# Puts one violation of the rule named into the clean tree.
offender() {
    case "$1" in
        header-actions)
            printf '%s\n' '<component><view><header_bar-actions><ui_button name="btn"/></header_bar-actions></view></component>' > "$ROOT/ui_xml/screen.xml" ;;
        overlay-width)
            printf '%s\n' '<component><view name="x" extends="overlay_panel" width="#overlay_width_destination"/></component>' > "$ROOT/ui_xml/overlay.xml" ;;
        icon-names)
            printf '%s\n' '<component><view><icon src="no_such_icon"/></view></component>' > "$ROOT/ui_xml/panel.xml" ;;
        responsive-token-scope)
            mkdir -p "$ROOT/ui_xml/components"
            printf '%s\n' '<component><consts><px name="card_gutter_small" value="8"/></consts></component>' > "$ROOT/ui_xml/components/card.xml" ;;
        modal-chrome-budget)
            printf '%s\n' '<component><view name="bad_modal" height="content" style_max_height="85%">' \
                '<lv_obj name="content" height="content" style_max_height="#dialog_content_max"/>' \
                '<lv_obj name="pinned_graphic" height="content"/><divider_horizontal/>' \
                '<lv_obj height="#button_height" flex_flow="row"/></view></component>' > "$ROOT/ui_xml/bad_modal.xml" ;;
        shipped-spacing-tokens)
            printf '%s\n' '<component><consts><px name="ghost" value="1"/></consts></component>' > "$ROOT/ui_xml/dev_panel.xml"
            printf '%s\n' 'int32_t o = theme_manager_get_spacing("ghost");' > "$ROOT/src/ghost.cpp" ;;
    esac
}

# A line the failure of the rule named prints.
finding_line() {
    case "$1" in
        header-actions) echo "<ui_button> in <header_bar-actions>" ;;
        overlay-width) echo "overlay_width_destination" ;;
        icon-names) echo "1 icon name(s) are not in ui_icon_codepoints.h" ;;
        responsive-token-scope) echo "card_gutter_small" ;;
        modal-chrome-budget) echo "❌ Modal chrome budget: 1 violation(s)" ;;
        shipped-spacing-tokens) echo '<px name="ghost"> is declared only in dev_panel.xml' ;;
    esac
}

setup() {
    REPO="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    QC_DIR="$BATS_TEST_TMPDIR/qc"
    mkdir -p "$QC_DIR"
    clean_tree
    CHECKER="$REPO/scripts/check_xml_rules.py"
}

# Runs the real qc_xml_rules with the tree given as the one it checks.
# $2 is the commit's STAGED_ONLY.
run_gate() {
    run bash -c 'cd "$1" && export PYTHONPATH="$3/scripts" && STAGED_ONLY="$2" QC_TMP="$4" &&
                 . "$3/scripts/qc/_lib.sh" && . "$3/scripts/qc/xml_rules.sh" && qc_xml_rules' \
        _ "$1" "$2" "$REPO" "$QC_DIR"
}

@test "a failure in any one rule fails the run and names that rule alone" {
    local rule other
    for rule in "${RULES[@]}"; do
        clean_tree
        offender "$rule"
        run python3 "$CHECKER" --root "$ROOT"
        [ "$status" -eq 1 ] || fail "$rule: expected exit 1, got $status: $output"
        contains "$(finding_line "$rule")" "$output" || fail "$rule did not report its finding"
        contains "Run: python3 scripts/check_xml_rules.py --rule $rule --list" "$output" || fail "$rule is not named"
        for other in "${RULES[@]}"; do
            [ "$other" != "$rule" ] || continue
            lacks "Run: python3 scripts/check_xml_rules.py --rule $other --list" "$output" ||
                fail "$rule's run also named $other"
        done
    done
}

@test "an icon scan that matches nothing is exit 2, alone and in the table" {
    printf '%s\n' '<component><view/></component>' > "$ROOT/ui_xml/panel.xml"
    run python3 "$CHECKER" --root "$ROOT" --rule icon-names
    [ "$status" -eq 2 ] || fail "alone: expected exit 2, got $status: $output"
    contains "No <icon> tags found at all" "$output"
    run python3 "$CHECKER" --root "$ROOT"
    [ "$status" -eq 2 ] || fail "table: expected exit 2, got $status: $output"
    contains "Run: python3 scripts/check_xml_rules.py --rule icon-names --list" "$output"
}

# A commit stages what it will contain; the working tree can hold anything.
# The gate's commit mode answers from the index, for the rules it runs.
staged_repo() {
    local repo="$BATS_TEST_TMPDIR/repo"
    mkdir -p "$repo/ui_xml" "$repo/include" "$repo/mk" "$repo/scripts"
    cp "$ROOT/include/ui_icon_codepoints.h" "$repo/include/"
    cp "$ROOT/mk/cross.mk" "$repo/mk/"
    cp "$CHECKER" "$repo/scripts/"
    git -C "$repo" init -q
    git -C "$repo" config user.email t@t
    git -C "$repo" config user.name t
    printf '%s\n' "$1" > "$repo/ui_xml/overlay.xml"
    # Everything the gate writes from the index at a commit has to be in it.
    git -C "$repo" add -A
    printf '%s\n' "$2" > "$repo/ui_xml/overlay.xml"
}

CLEAN_OVERLAY='<component><view name="x" extends="overlay_panel" title="X"><icon src="alert"/></view></component>'
BAD_OVERLAY='<component><view name="x" extends="overlay_panel" width="#overlay_width_destination"><icon src="alert"/></view></component>'
HEADER_OFFENDER='<component><view><header_bar-actions><ui_button name="btn"/></header_bar-actions></view></component>'

