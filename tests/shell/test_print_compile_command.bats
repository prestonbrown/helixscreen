#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# `make print-compile-command F=<source>` prints the command the source's object
# rule runs, as its .ccj fragment records it. scripts/compile_command.py trusts it

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
}

# stdout only: make's own "Error 1" lines go to stderr.
pcc() {
    scratch_make -s print-compile-command "$@" 2>/dev/null
}

@test "a src/ TU prints the app rule's command" {
    run pcc F=src/settings/config.cpp
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 1 ]
    contains "-include include/lvgl_pch.h" "$output"
    contains "-DHELIX_VERSION=\"$(cat VERSION.txt)\"" "$output"
    contains "-DLV_CONF_INCLUDE_SIMPLE" "$output"
    lacks "-Itests" "$output"
    [[ "$output" == *" -c src/settings/config.cpp" ]] || fail "not the file's command: $output"
}

@test "a tests/ TU carries the test rule's include path and the test binary's defines" {
    local app tst
    app=$(pcc F=src/settings/config.cpp)
    tst=$(pcc F=tests/unit/test_json_utils.cpp)
    contains " -Itests " "$tst"
    [[ "$tst" == *" -c tests/unit/test_json_utils.cpp" ]] || fail "not the file's command: $tst"
    # $(TEST_BIN)'s target-specific CXXFLAGS reach every test object through
    # inheritance; the test TU's command carries them once more than the app's.
    local flag want
    want=$(scratch_make -s print-var-TEST_BIN_CXXFLAGS)
    [ -n "$want" ] || fail "TEST_BIN_CXXFLAGS is empty"
    for flag in $want; do
        [ "$(grep -o -- " $flag " <<<"$tst " | wc -l)" -gt "$(grep -o -- " $flag " <<<"$app " | wc -l)" ] \
            || fail "$flag is not added to the tests/ command"
    done
}

check_target_specific_flags() {
    local objdir=$1 db obj flags src seen=0
    shift
    db=$(make_db "$@")
    while IFS= read -r line; do
        obj=${line%%: *}
        flags=${line#*+= }
        # A rule written with a variable is shown unexpanded; compare its value.
        if [[ $flags =~ ^\$\(([A-Za-z0-9_]+)\)$ ]]; then
            flags=$(scratch_make -s "$@" "print-var-${BASH_REMATCH[1]}" | tail -n 1)
        fi
        src="src/${obj#"$objdir"/}"
        src="${src%.o}.cpp"
        [ -f "$src" ] || continue
        seen=$((seen + 1))
        run pcc "$@" F="$src"
        [ "$status" -eq 0 ] || fail "no command for $src"
        contains " $flags " "$output "
    done < <(grep -E "^$objdir/[^ :]+\.o: CXXFLAGS \+= " <<<"$db")
    [ "$seen" -gt 0 ] || fail "the database showed no target-specific CXXFLAGS on any object"
}

@test "every target-specific CXXFLAGS on an app object reaches its source's command" {
    check_target_specific_flags build/obj
}

@test "compile-prereqs covers every prerequisite of the app and test object rules" {
    local db want have p
    db=$(make_db)
    have=$(grep -E '^compile-prereqs:' <<<"$db")
    [ -n "$have" ] || fail "no compile-prereqs target"
    for want in '^build/obj/%\.o: src/%\.cpp ' '^build/obj/tests/%\.o: tests/unit/%\.cpp '; do
        line=$(grep -E "$want" <<<"$db")
        [ -n "$line" ] || fail "no rule matching $want"
        for p in $(sed -e 's/^[^:]*: [^ ]* //' -e 's/|//' <<<"$line"); do
            contains " $p" "$have " || fail "compile-prereqs lacks $p"
        done
    done
}
