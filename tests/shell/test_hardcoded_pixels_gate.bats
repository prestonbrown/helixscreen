#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_hardcoded_pixels.py, the design-token gate. The
# quiet cases are required idioms (width="1" for flex, pad 0 as a reset).

load helpers

GATE="scripts/check_hardcoded_pixels.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/hardcoded_pixels"
    mkdir -p "$FIXTURE_DIR"
}

# Write $2 into a fixture file named $1 and run the gate over that file alone.
run_gate() {
    local name="$1" body="$2"
    printf '%s\n' "$body" > "$FIXTURE_DIR/$name"
    run python3 "$GATE" --list "$FIXTURE_DIR/$name"
}

@test "flags every shape of hardcoded pixel" {
    local row want attrs
    for row in \
        '[xml-pad]|style_pad_all="12"' \
        '[xml-pad]|style_margin_top="8"' \
        '[xml-pad]|style_margin_top="-8"' \
        'icon_button_size_lg|width="36"' \
        'xml-size      2|width="36" height="36"' \
        '[xml-tall]|style_min_height="280"' \
        '[xml-tall]|style_max_height="400"'; do
        IFS='|' read -r want attrs <<<"$row"
        run_gate loud.xml "<component><view><lv_obj $attrs/></view></component>"
        [ "$status" -eq 1 ] && contains "$want" "$output" || { echo "row: $row"; echo "$output"; return 1; }
    done

    run_gate pad.cpp 'void f() { lv_obj_set_style_pad_all(row, 12, 0); }'
    [ "$status" -eq 1 ] || fail "$output"
    contains "[cpp-pad]" "$output"

    # A dialog that sizes to content has no bound but the inner cap.
    run_gate unbounded.xml '<component>
  <view name="x" extends="ui_dialog" width="85%" height="content">
    <lv_obj name="content_container" height="content" style_max_height="400"/>
  </view>
</component>'
    [ "$status" -eq 1 ] || fail "$output"
    contains "[xml-tall]" "$output"
}

@test "silent on every allowed idiom" {
    # The outer dialog bounds these inner caps, so they never bind.
    printf '%s\n' '<component><view name="x" extends="ui_dialog" width="85%" height="90%">' \
        '<lv_obj name="list" height="content" style_max_height="300"/></view></component>' > "$FIXTURE_DIR/pct.xml"
    printf '%s\n' '<component><view name="x" extends="ui_dialog" width="70%" height="content" style_max_height="85%">' \
        '<lv_obj name="list" height="content" style_max_height="250"/></view></component>' > "$FIXTURE_DIR/max.xml"
    cat > "$FIXTURE_DIR/idioms.xml" <<'XML'
<component><view>
  <!-- The old style_pad_all="12" and width="36" are gone. -->
  <lv_obj style_max_height="220" style_min_height="60"/>
  <lv_obj width="1" flex_grow="1"/>
  <lv_obj style_pad_all="0" width="0"/>
  <lv_obj style_pad_all="#space_md" width="#icon_button_size_lg"/>
  <lv_obj width="100%" height="content"/>
  <lv_obj width="70%" style_min_width="320" style_max_width="480"/>
  <lv_obj width="9999"/>
</view></component>
XML
    printf '%s\n' 'void f() {' \
        '    lv_obj_set_style_pad_all(row, theme_manager_get_spacing("space_md"), 0);' \
        '    lv_obj_set_style_pad_top(divider, 1, 0);' \
        '    lv_obj_set_style_pad_all(row, 12, 0); // SIZE_OK: encoder pitch' '}' > "$FIXTURE_DIR/ok.cpp"
    run python3 "$GATE" --list "$FIXTURE_DIR"/{pct,max,idioms}.xml "$FIXTURE_DIR/ok.cpp"
    [ "$status" -eq 0 ] || fail "$output"
}

@test "--max-allowed passes at the count, asks to lower above it and warns below it" {
    printf '%s\n' '<component><view>
  <lv_obj style_pad_all="12" style_pad_top="8" style_pad_left="4"/>
</view></component>' > "$FIXTURE_DIR/ratchet.xml"
    local row max rc want
    for row in '3|0|== baseline' '5|0|ratchet the baseline down' '2|3|exceeds baseline'; do
        IFS='|' read -r max rc want <<<"$row"
        run python3 "$GATE" --max-allowed "$max" "$FIXTURE_DIR/ratchet.xml"
        [ "$status" -eq "$rc" ] && contains "$want" "$output" || { echo "row: $row"; echo "$output"; return 1; }
    done
}

# --staged-only scans the tree the commit will create, so another session's
# unstaged work cannot fail a clean commit.

GATE_ABS="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)/scripts/check_hardcoded_pixels.py"

# Build a throwaway git repo with a clean baseline. xml-pad fires on any
# style_pad_* literal >=2, so no globals.xml token table is needed.
setup_tmp_repo() {
    TMP_REPO="$(mktemp -d "${BATS_TEST_TMPDIR:-${BATS_TMPDIR:-/tmp}}/pixels-XXXXXX")"
    cd "$TMP_REPO" || return 1
    git init -q
    git config user.email "test@example.com"
    git config user.name "Test"
    mkdir -p ui_xml
    printf '<component><view>\n  <lv_obj width="#x"/>\n</view></component>\n' > ui_xml/base.xml
    git add -A && git commit -qm base
}

@test "--staged-only sees the STAGED version, not unstaged dirt heaped on top" {
    # A file can be staged clean and then gather more WT edits. The commit will
    # ship the staged (clean) blob; the hook must evaluate that one, not the
    # dirty WT copy a plain `read()` would pick up.
    setup_tmp_repo
    printf '<component><view>\n  <lv_obj width="#x"/>\n</view></component>\n' > ui_xml/base.xml
    git add ui_xml/base.xml
    printf '<component><view>\n  <lv_obj style_pad_all="12"/>\n</view></component>\n' > ui_xml/base.xml
    run python3 "$GATE_ABS" --staged-only --list
    [ "$status" -eq 0 ]
    [[ "$output" != *"[xml-pad]"* ]]
}
