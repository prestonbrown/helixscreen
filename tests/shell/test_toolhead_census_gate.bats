#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/check_toolhead_census.py: a control that moves the machine never ships without its lock.

load helpers

REPO_ROOT="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)"
GATE="$REPO_ROOT/scripts/check_toolhead_census.py"
SAVE='<bind_state_if_eq subject="z_offset_save_motion_blocked" state="disabled" ref_value="1"/>'

setup() {
    FIX="$BATS_TEST_TMPDIR/census"
    mkdir -p "$FIX/ui_xml/components" "$FIX/scripts"
    cd "$FIX" || return 1
    printf '1   ui_xml/motion.xml\n1   ui_xml/header_bar.xml\n# Links only.\n-   ui_xml/components/about.xml\n' \
        > scripts/toolhead_census.txt
    printf '<view><lv_button moves_machine="true"/></view>\n' > ui_xml/motion.xml
    printf '<view><lv_button name="header_save_z_offset">%s</lv_button></view>\n' "$SAVE" > ui_xml/header_bar.xml
    printf '<view><lv_obj clickable="true"/></view>\n' > ui_xml/components/about.xml
    printf '<view><lv_label text="hi"/></view>\n' > ui_xml/plain.xml
}

@test "each way a toolhead lock goes missing fails and names the file" {
    run python3 "$GATE" --root "$FIX"
    [ "$status" -eq 0 ] || { echo "$output"; return 1; }

    local file xml want old
    while IFS='|' read -r file xml want; do
        old=""
        [ -f "ui_xml/$file" ] && old="$(cat "ui_xml/$file")"
        printf '%s\n' "$xml" > "ui_xml/$file"
        run python3 "$GATE" --root "$FIX"
        [ "$status" -eq 1 ] || { echo "accepted: $xml"; return 1; }
        contains "ui_xml/$file" "$output"
        contains "$want" "$output"
        if [ -n "$old" ]; then printf '%s\n' "$old" > "ui_xml/$file"; else rm "ui_xml/$file"; fi
    done <<ROWS
new_panel.xml|<lv_obj><event_cb callback="on_tap"/></lv_obj>|have no row
motion.xml|<lv_label text="hi"/>|Drop the row
motion.xml|<lv_button/>|pins 1 toolhead guards and carries 0
motion.xml|<lv_button moves_machine="yes"/>|Spell it "true"
components/about.xml|<lv_button moves_machine="true"/>|does command the printer
motion.xml|<lv_button name="home">$SAVE</lv_button>|allowed only on the controls
plain.xml|<view moves_machine="\$typo"/>|declares no such prop
plain.xml|<bind_state_if_eq subject="print_active" state="disabled" ref_value="1"/>|disables a control on print_active
plain.xml|<bind_flag_if_eq subject="job_holds_machine" flag="hidden" ref_value="1"/>|names job_holds_machine
ROWS

    # Without its rows the check refuses rather than passing everything.
    rm scripts/toolhead_census.txt
    run python3 "$GATE" --root "$FIX"
    [ "$status" -eq 1 ]
}
