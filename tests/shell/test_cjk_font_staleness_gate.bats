#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_cjk_font_staleness.sh — the CJK bake gate.
#
# The runtime CJK font (assets/fonts/cjk/*.bin) is baked from the codepoints
# the translations, C++ sources, XML layouts and printer database actually
# use. A translated string whose
# glyph never got baked renders as tofu in zh/ja: no build error, no runtime
# warning, just boxes on the screen. The gate diffs the needed set (extracted
# by scripts/translations/cjk_charset.py — the same extractor the bake uses)
# against the manifest the bake records. The language chooser renders from the
# compiled .c fonts instead, so the gate also checks its characters against
# regen_text_fonts.sh's WIZARD_CJK.
#
# The fixtures deliberately contain no NotoSansCJK*.otf source fonts: those
# are gitignored downloads needed only to re-bake, and gating on their
# presence made every fresh clone and CI runner skip the check silently —
# a green gate that had checked nothing.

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

@test "green when the manifest covers every needed codepoint" {
    # 热 床 被 报 告 为 脏 污 (0x70ed 0x5e8a 0x88ab 0x62a5 0x544a 0x4e3a 0x810f 0x6c61)
    write_manifest 0x4e3a 0x544a 0x5e8a 0x62a5 0x6c61 0x70ed 0x810f 0x88ab
    run bash "$GATE" --root "$FIXTURE"
    [ "$status" -eq 0 ] || fail "expected exit 0, got $status: $output"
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

@test "extracts Hangul syllables from Korean translations" {
    printf 'sample: 가힣\n' > "$FIXTURE/translations/ko.yml"
    run python3 scripts/translations/cjk_charset.py --root "$FIXTURE"
    [ "$status" -eq 0 ] || fail "expected extraction to succeed, got $status: $output"
    echo "$output" | grep -q '^0xac00$' || fail "did not extract U+AC00: $output"
    echo "$output" | grep -q '^0xd7a3$' || fail "did not extract U+D7A3: $output"
}

@test "red when the manifest is missing entirely" {
    run bash "$GATE" --root "$FIXTURE"
    [ "$status" -eq 1 ] || fail "missing manifest must fail, got $status: $output"
    echo "$output" | grep -q "manifest not found" || fail "did not explain: $output"
}

@test "red when a scan side is empty rather than passing vacuously" {
    # A wiped manifest parses to an empty compiled set — that is a broken
    # state, not "nothing needed".
    write_manifest ""
    run bash "$GATE" --root "$FIXTURE"
    [ "$status" -eq 1 ] || fail "empty manifest must fail, got $status: $output"
    echo "$output" | grep -q "vacuously" || fail "did not name the vacuous pass: $output"
}

@test "red when the extraction itself finds nothing (broken scan)" {
    # No translations directory contents at all: cjk_charset.py refuses to
    # emit an empty needed-set, so a drifted matcher cannot read as a pass.
    rm -rf "$FIXTURE/translations" "$FIXTURE/ui_xml"
    write_manifest 0x4e3a
    run bash "$GATE" --root "$FIXTURE"
    [ "$status" -eq 1 ] || fail "empty needed-set must fail, got $status: $output"
}

@test "regen_text_fonts fails when the charset extractor fails" {
    # paste always exits 0, so a piped capture hides a failed scan: the bake
    # then skips on the empty set and the script still prints Done over stale
    # fonts. The script cds to its own parent, so it runs from a fixture tree
    # with placeholder fonts: the Latin and CJK fonts exist, so nothing is
    # downloaded, and the real assets/fonts is never written. python3 has
    # exactly one call before the bake, so a failing shim isolates the
    # extractor and the script exits before any bake runs.
    local RTF="$BATS_TEST_TMPDIR/regen_fixture"
    mkdir -p "$RTF/scripts" "$RTF/assets/fonts"
    cp scripts/regen_text_fonts.sh "$RTF/scripts/"
    : > "$RTF/assets/fonts/NotoSans-Regular.ttf"
    : > "$RTF/assets/fonts/NotoSans-Light.ttf"
    : > "$RTF/assets/fonts/NotoSans-Bold.ttf"
    : > "$RTF/assets/fonts/NotoSansCJKsc-Regular.otf"
    : > "$RTF/assets/fonts/NotoSansCJKjp-Regular.otf"
    mock_command_fail "python3"
    run bash "$RTF/scripts/regen_text_fonts.sh"
    [ "$status" -ne 0 ]
    grep -q "cjk_charset.py failed" <<<"$output"
    refute_sh 'grep -q "Done!" <<<"'"$output"'"'
}

# Hand-authored CJK outside the translation pipeline renders from the same baked
# font, so the gate has to see it too (#1622).

@test "red when a ui_xml file needs a codepoint the manifest lacks" {
    write_manifest 0x4e3a 0x544a 0x5e8a 0x62a5 0x6c61 0x70ed 0x810f 0x88ab
    mkdir -p "$FIXTURE/ui_xml"
    # 日 (0x65e5) appears only in the XML.
    echo '<lv_label text="日"/>' > "$FIXTURE/ui_xml/wizard_language_chooser.xml"
    run bash "$GATE" --root "$FIXTURE"
    [ "$status" -eq 1 ] || fail "expected exit 1, got $status: $output"
    echo "$output" | grep -q "0x65e5" || fail "did not name the missing codepoint: $output"
}

@test "red when printer_database.json needs a codepoint the manifest lacks" {
    write_manifest 0x4e3a 0x544a 0x5e8a 0x62a5 0x6c61 0x70ed 0x810f 0x88ab
    mkdir -p "$FIXTURE/assets/config"
    # 参 (0x53c2) appears only in the printer database.
    echo '{"prefix": "sys参"}' > "$FIXTURE/assets/config/printer_database.json"
    run bash "$GATE" --root "$FIXTURE"
    [ "$status" -eq 1 ] || fail "expected exit 1, got $status: $output"
    echo "$output" | grep -q "0x53c2" || fail "did not name the missing codepoint: $output"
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

@test "red when WIZARD_CJK cannot be read rather than passing vacuously" {
    write_manifest 0x4e3a 0x544a 0x5e8a 0x62a5 0x6c61 0x70ed 0x810f 0x88ab
    rm "$FIXTURE/scripts/regen_text_fonts.sh"
    run bash "$GATE" --root "$FIXTURE"
    [ "$status" -eq 1 ] || fail "expected exit 1, got $status: $output"
    echo "$output" | grep -q "vacuously" || fail "did not name the vacuous pass: $output"
}
