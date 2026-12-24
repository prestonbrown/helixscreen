#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# The dialog-content rule of scripts/check_xml_rules.py: a dialog holds a
# confirmation or a one-word answer, and its baseline only shrinks.

load helpers

setup() {
    REPO_ROOT="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)"
    ROOT="$BATS_TEST_TMPDIR/tree"
    mkdir -p "$ROOT/ui_xml" "$ROOT/scripts"
    # A row that hides its switch inside a component.
    echo '<component><view name="row"><ui_switch/></view></component>' > "$ROOT/ui_xml/toggle_row.xml"
}

# gate STATUS BODY [EXPECTED_OUTPUT [BASE]]: run the rule over one dialog.
gate() {
    echo "<component><view extends=\"${4:-dialog_frame}\">$2</view></component>" > "$ROOT/ui_xml/ask_modal.xml"
    run python3 "$REPO_ROOT/scripts/check_xml_rules.py" --rule dialog-content --root "$ROOT"
    [ "$status" -eq "$1" ] || { echo "status $status, want $1 for $2: $output"; return 1; }
    [[ "$output" == *"${3-}"* ]] || { echo "no '$3' in: $output"; return 1; }
}

@test "a dialog with a list, its own scroll area or many settings fails; one answer passes" {
    local field='<text_input name="n"/>' buttons='<modal_button_row/>'
    local choices='<lv_obj><choice_button/><choice_button/><choice_button/></lv_obj>'
    gate 1 '<repeat count="rows"><text_body/></repeat>' "a list (<repeat>)"
    gate 1 '<lv_obj name="rows" flex_flow="column"/>' "a list filled from C++ (rows)"
    gate 1 '<lv_obj style_flex_flow="column"/>' "a list filled from C++ (lv_obj)"
    gate 1 '<lv_obj name="box" scrollable="true"><icon/></lv_obj>' "a scroll area of its own (box)"
    gate 1 "$field$field" "2 text fields"
    echo "<component><view extends=\"dialog_frame\">$field</view></component>" > "$ROOT/ui_xml/one_field.xml"
    gate 1 "$field" "2 text fields" one_field # a dialog built on another dialog
    gate 1 "<toggle_row/><toggle_row/>$choices" "3 settings"

    gate 0 "<dialog_frame-body scrollable=\"true\"><text_body/>$field</dialog_frame-body>$buttons"
    gate 0 "$field<toggle_row/>$choices$buttons"
    # A long message scrolls inside a confirmation.
    gate 0 '<lv_obj scrollable="true"><text_body/></lv_obj><modal_button_row/>'
    gate 0 '<lv_obj scrollable="true"><ui_markdown/></lv_obj><modal_button_row/>'
    gate 1 "$field$field" "2 text fields" lv_obj # a card of its own, named a modal
    gate 0 "<!-- DIALOG_OK: the firmware asks --> $field$field"
}

@test "a baseline line passes its dialog and fails once the dialog is fixed" {
    echo ask_modal > "$ROOT/scripts/dialog_content_baseline.txt"
    gate 0 '<repeat count="rows"><text_body/></repeat>'
    gate 1 '<text_input name="n"/>' "delete the line: ask_modal"
    # Nor does a branch add a line to the list it forked from.
    : > "$ROOT/scripts/dialog_content_baseline.txt"
    git -C "$ROOT" init -q -b main && git -C "$ROOT" add scripts
    git -C "$ROOT" -c user.name=t -c user.email=t@t commit -qm base && git -C "$ROOT" checkout -qb work
    echo ask_modal > "$ROOT/scripts/dialog_content_baseline.txt"
    gate 1 '<repeat count="rows"><text_body/></repeat>' "this branch adds to it"
}
