#!/usr/bin/env bats
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the modal-chrome-budget rule of scripts/check_xml_rules.py (#1277).
#
# Both halves of the contract are pinned: the shape it must catch (a pinned
# block below the scroll area, which clips the button row off the card) and the
# shapes it must stay quiet about. The silent cases matter as much as the loud
# ones — a gate that fires on correct markup gets switched off, and then it
# protects nothing.

load helpers

setup() {
    REPO_ROOT="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)"
    GATE="${REPO_ROOT}/scripts/check_xml_rules.py --rule modal-chrome-budget"
    FIXTURE="$(mktemp -d)"
    mkdir -p "${FIXTURE}/ui_xml"
}

teardown() {
    rm -rf "${FIXTURE}"
}

# gate STATUS FILE CARD_CAP VIEW_BODY [EXPECTED_OUTPUT]: run the rule over one dialog.
gate() {
    rm -f "${FIXTURE}"/ui_xml/*.xml
    printf '<component>\n<api><slot name="footer" target="frame_footer"/></api>\n<view name="%s" extends="ui_dialog" height="content" style_max_height="%s">\n%b\n</view>\n</component>\n' \
        "$2" "$3" "$4" > "${FIXTURE}/ui_xml/$2.xml"
    run python3 ${GATE} --root "${FIXTURE}"
    [ "$status" -eq "$1" ] || { echo "row $2: status $status, want $1: $output"; return 1; }
    [[ "$output" == *"${5-}"* ]] || { echo "row $2: no '$5' in: $output"; return 1; }
}

@test "flags chrome over the shared card budget and stays quiet within it" {
    local body='<lv_obj name="content" height="content" style_max_height="#dialog_content_max"/>'
    local pinned_cap="${body/content_max/content_pinned_max}"
    local block='<lv_obj name="pinned_graphic" height="content"/>'
    local row='<divider_horizontal/>\n<modal_button_row/>'
    local raw_row='<lv_obj height="#button_height" flex_flow="row"/>'
    local foot='<lv_obj name="frame_footer" height="content" flex_flow="column"/>'
    local frame='<lv_obj name="frame_body" height="content" style_max_height="#dialog_content_max"/>'
    local can='<bind_flag_if_eq subject="can_act" flag="hidden" ref_value="0"/>'

    gate 1 pinned_block 85% "$body\n$block\n<divider_horizontal/>\n$raw_row" pinned_block.xml
    gate 1 second_pinned 85% "$pinned_cap\n$block\n<lv_obj name=\"two\" height=\"content\"/>\n$row"
    gate 1 two_rows 85% "$body\n$row\n<divider_horizontal/>\n$raw_row" two_rows
    gate 1 raised_cap 90% "$body\n$row" 90%
    gate 1 before_footer_slot 85% "$frame\n$block\n$foot"
    gate 1 stuffed_wrapper 85% "$body\n<lv_obj name=\"actions\" height=\"content\">\n$block\n<modal_button_row/>\n</lv_obj>"

    gate 0 reference_shape 85% "$body\n<divider_horizontal/>\n$raw_row"
    gate 0 footer_slot 85% "$frame\n$foot"
    gate 0 one_pinned 85% "$pinned_cap\n$block\n$row"
    # Two forms swapping on one subject never add their heights together.
    gate 0 exclusive 85% "<lv_obj name=\"form\" height=\"content\" style_max_height=\"#dialog_content_max\"><bind_flag_if_eq subject=\"c\" flag=\"hidden\" ref_value=\"1\"/></lv_obj>\n<lv_obj name=\"connecting\" height=\"#h\"><bind_flag_if_eq subject=\"c\" flag=\"hidden\" ref_value=\"0\"/></lv_obj>\n<divider_horizontal/>\n$raw_row"
    gate 0 wrapping_buttons 85% "$body\n<lv_obj name=\"button_container\" height=\"content\" flex_flow=\"row_wrap\"/>"
    gate 0 wrapped_row 85% "$body\n<lv_obj name=\"actions\" height=\"content\">\n$can\n<modal_button_row/>\n</lv_obj>"
    # A card sized by itself, with no shared content token, is outside the budget.
    gate 0 self_sized 520 "<lv_obj name=\"content\" height=\"content\" style_max_height=\"400\"/>\n$row"
    gate 0 opted_out 85% "<!-- MODAL_CHROME_OK: deliberate -->\n$body\n$block\n$row"
}
