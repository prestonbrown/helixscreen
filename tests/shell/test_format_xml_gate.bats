#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/format-xml.py. A file it cannot parse is a failure, not a clean
# file. LVGL state selectors (`style_bg_opa:checked`) read as namespace prefixes to an XML
# parser, so they are round-tripped through a sentinel that must stay out of values and text.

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

@test "state selectors and colons in values survive formatting, and malformed XML exits non-zero" {
    printf '%s' '<?xml version="1.0"?>
<component>
  <view extends="lv_obj">
    <ui_button name="b" style_bg_opa:checked="0" style_radius:checked="4" style_text_color:disabled="#muted"/>
    <lv_label name="l" text="ETA 9:30" src="http://example.com/x" style_text_color:checked="#text"/>
  </view>
</component>
' > "$FIXTURE_DIR/rt.xml"
    run "$PY" "$FORMATTER" "$FIXTURE_DIR/rt.xml"
    [ "$status" -eq 0 ]
    local want
    for want in 'style_bg_opa:checked="0"' 'style_radius:checked="4"' 'style_text_color:disabled="#muted"' \
        'text="ETA 9:30"' 'src="http://example.com/x"'; do
        grep -qF "$want" "$FIXTURE_DIR/rt.xml" || { echo "lost: $want"; return 1; }
    done
    refute_grep 'LVGL_STATE_COLON' "$FIXTURE_DIR/rt.xml"

    printf '<view><lv_obj a="1"></view>\n' > "$FIXTURE_DIR/broken.xml"
    run "$PY" "$FORMATTER" --check "$FIXTURE_DIR/broken.xml"
    [ "$status" -ne 0 ]
    lacks "All files properly formatted" "$output"
}
