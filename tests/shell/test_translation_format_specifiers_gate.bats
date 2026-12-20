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

make_fixture() {
    # $1: directory receiving the sink file; $2: file name; $3: sink body
    local d="${BATS_TEST_TMPDIR}/f"
    mkdir -p "$d/src" "$d/include" "$d/trans"
    printf '%s\n' "$3" > "$d/$1/$2"
    cat > "$d/trans/ru.yml" <<'YML'
translations:
  '%d lanes': '%s каналов'
YML
    printf '%s' "$d"
}

@test "a placeholder-swapped translation fails for a cpp-carried format" {
    local d
    d="$(make_fixture src a.cpp 'void f(int n) { char b[64]; snprintf(b, sizeof(b), lv_tr("%d lanes"), n); }')"
    run python3 "$GATE" --src "$d/src" --trans "$d/trans"
    [ "$status" -eq 1 ]
}

@test "a placeholder-swapped translation fails for a header-carried format" {
    local d
    d="$(make_fixture include a.h 'inline void f(int n) { char b[64]; snprintf(b, sizeof(b), lv_tr("%d lanes"), n); }')"
    run python3 "$GATE" --src "$d/include" --trans "$d/trans"
    [ "$status" -eq 1 ]
}

@test "a matching translation passes" {
    local d="${BATS_TEST_TMPDIR}/ok"
    mkdir -p "$d/src" "$d/trans"
    printf '%s\n' 'void f(int n) { char b[64]; snprintf(b, sizeof(b), lv_tr("%d lanes"), n); }' > "$d/src/a.cpp"
    cat > "$d/trans/ru.yml" <<'YML'
translations:
  '%d lanes': '%d каналов'
YML
    run python3 "$GATE" --src "$d/src" --trans "$d/trans"
    [ "$status" -eq 0 ]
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

@test "a tr_plural format is checked through the call" {
    local d
    d="$(plural_fixture "  '%d lanes': '%s каналов'")"
    run python3 "$GATE" --src "$d/src" --trans "$d/trans"
    [ "$status" -eq 1 ]
    [[ "$output" == *"%d lanes"* ]]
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

@test "matching plural forms pass" {
    local d
    d="$(plural_fixture "  '%d lanes':
    one: '%d канал'
    few: '%d канала'
    many: '%d каналов'
    other: '%d канала'")"
    run python3 "$GATE" --src "$d/src" --trans "$d/trans"
    [ "$status" -eq 0 ]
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

@test "a fmt translation reordered with numbered fields passes" {
    local d
    d="$(fmt_fixture '{1:.1f} mm 위치의 {0}')"
    run python3 "$GATE" --src "$d/src" --trans "$d/trans"
    [ "$status" -eq 0 ]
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
