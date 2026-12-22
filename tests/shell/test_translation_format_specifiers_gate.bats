#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_translation_format_specifiers.py. A translated
# format string that swaps a placeholder (%d -> %s) crashes or throws at
# runtime (#1073). The gate must see the sink wherever it lives - including
# headers: ams_error.h carries runtime-translated fmt::format sites, and a
# source scan of *.cpp alone is blind to them.

GATE="scripts/check_translation_format_specifiers.py"

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
}

# tr_plural("1 lane", "%d lanes", n) hands back either key, or any of the
# plural key's per-category forms, for the same arguments.
plural_fixture() {
    # $1: ru.yml body (indented under translations:)
    local d="${BATS_TEST_TMPDIR}/p"
    mkdir -p "$d/src" "$d/trans"
    printf '%s\n' 'void f(int n) { char b[64]; snprintf(b, sizeof(b), helix::ui::tr_plural("1 lane", "%d lanes", n), n); }' > "$d/src/a.cpp"
    printf 'translations:\n%s\n' "$1" > "$d/trans/ru.yml"
    printf '%s' "$d"
}

@test "a swapped placeholder fails for a cpp format, a header format and a tr_plural call" {
    local d key
    d="$(plural_fixture "  '%d lanes': '%s каналов'
  '%d spools': '%s катушек'
  '%d fans': '%s вентиляторов'")"
    echo 'void g(int n) { char b[64]; snprintf(b, sizeof(b), lv_tr("%d spools"), n); }' > "$d/src/b.cpp"
    echo 'inline void h(int n) { char b[64]; snprintf(b, sizeof(b), lv_tr("%d fans"), n); }' > "$d/src/c.h"
    run python3 "$GATE" --src "$d/src" --trans "$d/trans"
    [ "$status" -eq 1 ]
    for key in '%d lanes' '%d spools' '%d fans'; do
        [[ "$output" == *"source : '$key'"* ]] || { echo "row: $key not reported: $output"; return 1; }
    done
}

@test "a placeholder-swapped plural form fails" {
    local d
    d="$(plural_fixture "  '%d lanes':
    one: '%d канал'
    few: '%s канала'
    many: '%d каналов'
    other: '%d канала'")"
    run python3 "$GATE" --src "$d/src" --trans "$d/trans"
    [ "$status" -eq 1 ]
    [[ "$output" == *"%s канала"* ]]
}

@test "a placeholder-swapped form in the plural file fails" {
    local d
    d="$(plural_fixture "  '%d lanes': '%d канала'")"
    mkdir -p "$d/trans/plurals"
    printf '%s\n' 'translations:' "  '%d lanes':" "    one: '%d канал'" "    few: '%s канала'" \
        > "$d/trans/plurals/ru.yml"
    run python3 "$GATE" --src "$d/src" --trans "$d/trans"
    [ "$status" -eq 1 ]
    [[ "$output" == *"%s канала"* ]]
}

# {fmt} fields: a reordered translation must carry each type to the argument
# the source gave it, or fmt::format throws on the mismatched argument.
fmt_fixture() {
    # $1: ko.yml value for '{} at {:.1f} mm'
    local d="${BATS_TEST_TMPDIR}/fmt"
    mkdir -p "$d/src" "$d/trans"
    printf '%s\n' 'void f(const char* s, float z) { auto t = fmt::format(fmt::runtime(lv_tr("{} at {:.1f} mm")), s, z); }' > "$d/src/a.cpp"
    printf "translations:\n  '{} at {:.1f} mm': '%s'\n" "$1" > "$d/trans/ko.yml"
    printf '%s' "$d"
}

@test "a fmt translation that moves a float type onto a string argument fails" {
    local d
    d="$(fmt_fixture '{:.1f} mm 위치의 {}')"
    run python3 "$GATE" --src "$d/src" --trans "$d/trans"
    [ "$status" -eq 1 ]
}

@test "a fmt translation that mixes auto and numbered fields fails" {
    local d
    d="$(fmt_fixture '{1:.1f} mm 위치의 {}')"
    run python3 "$GATE" --src "$d/src" --trans "$d/trans"
    [ "$status" -eq 1 ]
}

# A key marked TR_NOOP() is formatted later through lv_tr() on a variable, out of
# any sink scan's sight; one carrying fields is a {fmt} format all the same.
@test "a fmt translation of a TR_NOOP key with an extra field fails" {
    local d="${BATS_TEST_TMPDIR}/noop"
    mkdir -p "$d/src" "$d/trans"
    printf '%s\n' 'const char* k = TR_NOOP("Update to v{} failed");' > "$d/src/a.cpp"
    printf "translations:\n  'Update to v{} failed': '{} {} fehlgeschlagen'\n" > "$d/trans/de.yml"
    run python3 "$GATE" --src "$d/src" --trans "$d/trans"
    [ "$status" -eq 1 ]
    printf "translations:\n  'Update to v{} failed': 'Update auf v{} fehlgeschlagen'\n" > "$d/trans/de.yml"
    run python3 "$GATE" --src "$d/src" --trans "$d/trans"
    [ "$status" -eq 0 ]
}
