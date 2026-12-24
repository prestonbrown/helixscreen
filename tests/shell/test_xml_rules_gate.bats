#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# The table of scripts/check_xml_rules.py and its gate, qc_xml_rules
# (scripts/qc/xml_rules.sh): which rules a run selects, that a run opens each
# ui_xml file once, what a commit's gate reads, and what the gate

load helpers

RULES=(footer-actions header-actions overlay-width icon-names responsive-token-scope modal-chrome-budget dialog-content shipped-spacing-tokens)

# A clean tree: ui_xml/panel.xml and every other input the eight rules read.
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
        footer-actions)
            printf '%s\n' '<component><view extends="overlay_panel"><overlay_panel-footer_actions><ui_button name="btn"/></overlay_panel-footer_actions></view></component>' > "$ROOT/ui_xml/screen.xml" ;;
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
            printf '%s\n' '<component><view name="bad_card" height="content" style_max_height="85%">' \
                '<lv_obj name="content" height="content" style_max_height="#dialog_content_max"/>' \
                '<lv_obj name="pinned_graphic" height="content"/><divider_horizontal/>' \
                '<lv_obj height="#button_height" flex_flow="row"/></view></component>' > "$ROOT/ui_xml/bad_card.xml" ;;
        dialog-content)
            printf '%s\n' '<component><view name="list_modal" extends="dialog_frame"><repeat count="rows"><text_body/></repeat></view></component>' > "$ROOT/ui_xml/list_modal.xml" ;;
        shipped-spacing-tokens)
            printf '%s\n' '<component><consts><px name="ghost" value="1"/></consts></component>' > "$ROOT/ui_xml/dev_panel.xml"
            printf '%s\n' 'int32_t o = theme_manager_get_spacing("ghost");' > "$ROOT/src/ghost.cpp" ;;
    esac
}

# A line the failure of the rule named prints.
finding_line() {
    case "$1" in
        footer-actions) echo "<ui_button> in <overlay_panel-footer_actions>" ;;
        header-actions) echo "<ui_button> in <header_bar-actions>" ;;
        overlay-width) echo "overlay_width_destination" ;;
        icon-names) echo "1 icon name(s) are not in ui_icon_codepoints.h" ;;
        responsive-token-scope) echo "card_gutter_small" ;;
        modal-chrome-budget) echo "❌ Modal chrome budget: 1 violation(s)" ;;
        dialog-content) echo "ui_xml/list_modal.xml: a list (<repeat>)" ;;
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

