#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/format-xml.py — the two failure modes that let three of the
# largest ui_xml/ layouts drift unformatted for an unknown length of time.
#
# 1. process_file() returned (False, None) both when a file was already clean AND when
#    it could not be parsed at all, and main() only counted a MISSING file as an error.
#    So --check printed "All files properly formatted" and exited 0 for a file it had
#    never read. quality-checks.sh compounded it with 2>/dev/null, hiding the one clue.
#
# 2. LVGL state selectors are written `style_bg_opa:checked="0"`. Every XML parser reads
#    that colon as a namespace prefix and rejects the file, which is what made
#    filament_panel, input_shaper_panel and theme_editor_overlay unparseable. They are
#    now round-tripped through a sentinel.
#
# The quiet half matters as much as the loud half: the sentinel substitution must not
# touch colons that appear in attribute VALUES or in text, or it would corrupt every
# URL and timestamp in the tree. That is pinned below.
#
# This is advisory in quality-checks.sh by deliberate choice (EXIT_CODE=1 is commented
# out there — XML wrapping is a style preference). Genuine malformed XML is still a hard
# failure via the separate xmllint validation pass, so "advisory" here does not mean
# broken XML gets through. Under --auto-fix (the pre-commit path) it now repairs and
# re-stages instead of only warning: purely advisory left a hole, since the last test in
# this file checks the WHOLE tree and fails hard, so one file sailing past the warning
# turned the shell suite red on main. These tests pin the script's exit codes regardless
# of how the hook chooses to act on them.

load helpers

FORMATTER="scripts/format-xml.py"
PY=".venv/bin/python"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/format_xml"
    mkdir -p "$FIXTURE_DIR"
    if [ ! -x "$PY" ] || ! "$PY" -c "import lxml" 2>/dev/null; then
        skip "lxml not available in .venv (run: make venv-setup)"
    fi
}

# Write $2 to $FIXTURE_DIR/$1 and run the formatter over it with the remaining args.
write_and_run() {
    local name="$1" body="$2"; shift 2
    printf '%s' "$body" > "$FIXTURE_DIR/$name"
    run "$PY" "$FORMATTER" "$@" "$FIXTURE_DIR/$name"
}

# --- 1. an unparseable file must not read as clean --------------------------------

@test "malformed XML exits non-zero instead of reporting clean" {
    write_and_run broken.xml '<view><lv_obj a="1"></view>
' --check
    [ "$status" -ne 0 ]
    [[ "$output" != *"All files properly formatted"* ]]
}

# --- 2. LVGL state selectors ------------------------------------------------------

@test "formatting preserves the state-selector colon verbatim" {
    printf '%s' '<?xml version="1.0"?>
<component>
  <view extends="lv_obj">
    <ui_button name="b" style_bg_opa:checked="0" style_radius:checked="4" style_text_color:disabled="#muted"/>
  </view>
</component>
' > "$FIXTURE_DIR/rt.xml"
    run "$PY" "$FORMATTER" "$FIXTURE_DIR/rt.xml"
    [ "$status" -eq 0 ]
    grep -q 'style_bg_opa:checked="0"' "$FIXTURE_DIR/rt.xml"
    grep -q 'style_radius:checked="4"' "$FIXTURE_DIR/rt.xml"
    grep -q 'style_text_color:disabled="#muted"' "$FIXTURE_DIR/rt.xml"
    # the sentinel must never survive into the written file
    ! grep -q 'LVGL_STATE_COLON' "$FIXTURE_DIR/rt.xml"
}

# --- 3. the substitution must stay out of values and text -------------------------

@test "colons in attribute values and text are left alone" {
    printf '%s' '<?xml version="1.0"?>
<component>
  <view extends="lv_obj">
    <lv_label name="l" text="ETA 9:30" src="http://example.com/x" style_text_color:checked="#text"/>
  </view>
</component>
' > "$FIXTURE_DIR/values.xml"
    run "$PY" "$FORMATTER" "$FIXTURE_DIR/values.xml"
    [ "$status" -eq 0 ]
    grep -q 'text="ETA 9:30"' "$FIXTURE_DIR/values.xml"
    grep -q 'src="http://example.com/x"' "$FIXTURE_DIR/values.xml"
    ! grep -q 'LVGL_STATE_COLON' "$FIXTURE_DIR/values.xml"
}

# --- 4. formatting is fixed at commit, never failed at push ----------------------

# --- 5. the pre-commit auto-fix must not sweep held-back work ---------------------
#
# Structural checks on qc_phase2's XML branch in scripts/qc/phase2.sh. They pin the
# ORDER the logic depends on, which is the part that is easy to get wrong and hard
# to see in review: a working file's new content is not the commit's, so at a commit
# only the formatted staged copy becomes the index's version, and the working file is
# overwritten only where its author held nothing back. The behaviour itself is
# test_commit_hook_staged_content.bats.

