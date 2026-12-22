#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/lvgl96_rename.py --check, which the lvgl-deprecated design
# ratchet (scripts/design_ratchets.py) runs over a change's files.
#
# LV_DISABLE_API_MAPPING turns a renamed LVGL name into a compile error, but the
# generic flag calls (lv_obj_add_flag, lv_obj_has_flag, ...) are real functions LVGL
# only marks deprecated, and the build keeps deprecation a warning. This check names
# a new one. It also keeps helix::ui::obj_set_flags()/obj_has_flags() to the
# flags LVGL gives no per-flag function, so the wrapper cannot hide a hidden-flag
# toggle from the declarative-UI gates.

GATE="scripts/lvgl96_rename.py"

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}"
    FILE="$DIR/demo.cpp"
}

@test "a generic flag call, an API-map name and the wrapper on a flag with its own setter fail" {
    printf '%s\n' 'void f(lv_obj_t* w, lv_subject_t* s, bool v) {' \
        '    lv_obj_add_flag(w, LV_OBJ_FLAG_HIDDEN);' \
        '    lv_subject_copy_string(s, "x");' \
        '    helix::ui::obj_set_flags(w, LV_OBJ_FLAG_HIDDEN, v);' \
        '    if (obj_has_flags(w, LV_OBJ_FLAG_CLICKABLE)) return;' '}' > "$FILE"
    run python3 $GATE --check "$FILE"
    [ "$status" -eq 1 ]
    local want
    for want in '2: lv_obj_add_flag' '3: lv_subject_copy_string' '4: obj_set_flags' '5: obj_has_flags'; do
        contains "demo.cpp:$want" "$output" || { echo "not caught: $want"; echo "$output"; return 1; }
    done
}

@test "marker flags, run-time masks, new names, comments, strings and the opt-out pass" {
    printf '%s\n' 'void f(lv_obj_t* w, lv_obj_flag_t m) {' \
        '    helix::ui::obj_set_flags(w, kPanelWidgetTileFlag, true);' \
        '    helix::ui::obj_set_flags(w, LV_OBJ_FLAG_USER_4, true);' \
        '    if (helix::ui::obj_has_flags(w, m)) return;' \
        '    lv_obj_set_hidden(w, true);' \
        '    // lv_obj_add_flag(w, LV_OBJ_FLAG_HIDDEN) is deprecated' \
        '    log("lv_obj_add_flag");' \
        '    lv_obj_has_flag(w, f); // LV_DEPRECATED_OK: generic helper' '}' > "$FILE"
    run python3 $GATE --check "$FILE"
    [ "$status" -eq 0 ] || fail "$output"
}
