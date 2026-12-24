#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_cjk_font_staleness.sh: every codepoint the app
# uses is in the baked CJK font's manifest, else it renders as tofu. The language
# chooser renders from the .c fonts, so WIZARD_CJK is checked too (#1622).

GATE="scripts/check_cjk_font_staleness.sh"

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE="${BATS_TEST_TMPDIR:-$(mktemp -d)}/cjk_stale"
    mkdir -p "$FIXTURE/translations" "$FIXTURE/assets/fonts/cjk"
    cat > "$FIXTURE/translations/zh.yml" <<'YML'
bed_status:
  dirty: '热床被报告为脏污'
YML
    # A chooser using 热 (0x70ed), which the translation manifest already
    # covers, and a WIZARD_CJK that compiles it.
    mkdir -p "$FIXTURE/ui_xml" "$FIXTURE/scripts"
    echo '<text_body text="热"/>' > "$FIXTURE/ui_xml/wizard_language_chooser.xml"
    write_wizard_cjk 0x70ed
}

write_wizard_cjk() {
    local IFS=,
    printf 'WIZARD_CJK="%s"\n' "$*" > "$FIXTURE/scripts/regen_text_fonts.sh"
}

write_manifest() {
    printf '%s\n' "$@" > "$FIXTURE/assets/fonts/cjk/.cjk_codepoints.manifest"
}

@test "red when a translation needs a codepoint the manifest lacks" {
    # Drop 污 (0x6c61): the dirty-bed string now renders tofu.
    write_manifest 0x4e3a 0x544a 0x5e8a 0x62a5 0x70ed 0x810f 0x88ab
    run bash "$GATE" --root "$FIXTURE"
    [ "$status" -eq 1 ] || fail "expected exit 1, got $status: $output"
    echo "$output" | grep -q "0x6c61" || fail "did not name the missing codepoint: $output"
    echo "$output" | grep -q "污" || fail "did not show the missing character: $output"
    echo "$output" | grep -q "regen-text-fonts" || fail "did not say how to fix it: $output"
}

@test "red when the language chooser shows a codepoint WIZARD_CJK does not compile" {
    # 中 (0x4e2d) is in the runtime manifest, so the .bin fonts are fine, but
    # the chooser renders before any .bin loads: it draws tofu unless the .c
    # fonts carry it.
    write_manifest 0x4e2d 0x4e3a 0x544a 0x5e8a 0x62a5 0x6c61 0x70ed 0x810f 0x88ab
    echo '<text_body text="热中"/>' > "$FIXTURE/ui_xml/wizard_language_chooser.xml"
    run bash "$GATE" --root "$FIXTURE"
    [ "$status" -eq 1 ] || fail "expected exit 1, got $status: $output"
    echo "$output" | grep -q "WIZARD_CJK" || fail "did not name WIZARD_CJK: $output"
    echo "$output" | grep -q "0x4e2d" || fail "did not name the missing codepoint: $output"
    refute_sh 'grep -q "0x70ed" <<<"'"$output"'"'
}
