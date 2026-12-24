#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_asan_leaks.py, the at-exit LeakSanitizer ratchet
# (#1279). gcc and clang spell the same frame differently (return types, lambda
# names, columns, absolute paths); one leak site must still be one key.

load helpers

GATE="scripts/check_asan_leaks.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/asan_leaks"
    mkdir -p "$FIXTURE_DIR"
    LOG="$FIXTURE_DIR/run.log"
    BASE="$FIXTURE_DIR/baseline.txt"
    : > "$LOG"
}

# One complete leak report around the appended blocks.
finish_run() { # $1=bytes $2=allocations
    printf 'SUMMARY: AddressSanitizer: %s byte(s) leaked in %s allocation(s).\n' "$1" "$2" >> "$LOG"
    printf 'test cases: 100 | 100 passed\nassertions: 500 | 500 passed\n' >> "$LOG"
}

leak_header() {
    printf 'ERROR: LeakSanitizer: detected memory leaks\n' >> "$LOG"
}

frame() { # $1=frame# $2=rest
    printf '    #%s 0x000000000042 in %s\n' "$1" "$2" >> "$LOG"
}

run_gate() { run python3 "$GATE" --baseline "$BASE" "$LOG"; }

# The clang/CI spelling: absolute path through tests/unit/../../, line:column.
clang_ui_button_log() {
    leak_header
    printf 'Direct leak of 7168 byte(s) in 128 object(s) allocated from:\n' >> "$LOG"
    frame 0 'operator new(unsigned long) (/home/runner/work/helixscreen/helixscreen/build/bin/helix-tests-asan+0x351a24d) (BuildId: dead)'
    frame 1 '(anonymous namespace)::ui_button_create(_lv_xml_parser_state_t*, char const**) /home/runner/work/helixscreen/helixscreen/tests/unit/../../src/ui/components/ui_button.cpp:562:26'
    frame 2 'view_start_element_handler /home/runner/work/helixscreen/helixscreen/lib/helix-xml/src/xml/lv_xml.c:2323:23'
    finish_run 7168 128
}

# The gcc spelling: no column, no return type, an absolute home path.
gcc_ui_button_log() {
    leak_header
    printf 'Direct leak of 7168 byte(s) in 128 object(s) allocated from:\n' >> "$LOG"
    frame 0 'operator new(unsigned long) ../../../../src/libsanitizer/asan/asan_new_delete.cpp:95'
    frame 1 'ui_button_create(_lv_xml_parser_state_t*, char const**) /home/pbrown/Code/Printing/helixscreen/src/ui/components/ui_button.cpp:568'
    frame 2 'view_start_element_handler /home/pbrown/Code/Printing/helixscreen/lib/helix-xml/src/xml/lv_xml.c:2401'
    finish_run 7168 128
}

@test "a clang baseline accepts the gcc spelling, and a new origin or a bigger leak fails" {
    clang_ui_button_log
    run python3 "$GATE" --write-baseline "$BASE" "$LOG"
    [ "$status" -eq 0 ]
    grep -q '^src/ui/components/ui_button\.cpp::ui_button_create$' "$BASE"

    : > "$LOG"
    gcc_ui_button_log
    run_gate
    [ "$status" -eq 0 ]
    contains 'no new origins' "$output"

    : > "$LOG"
    leak_header
    printf 'Direct leak of 144 byte(s) in 2 object(s) allocated from:\n' >> "$LOG"
    frame 0 'operator new(unsigned long) (helix-tests-asan+0x351a24d)'
    frame 1 'ui_split_button_create(_lv_xml_parser_state_t*, char const**) src/ui/components/ui_split_button.cpp:435:18'
    finish_run 144 2
    run_gate
    [ "$status" -ne 0 ]
    contains 'ui_split_button_create' "$output"

    : > "$LOG"
    leak_header
    printf 'Direct leak of 999999 byte(s) in 999 object(s) allocated from:\n' >> "$LOG"
    frame 0 'operator new(unsigned long) (helix-tests-asan+0x351a24d)'
    frame 1 '(anonymous namespace)::ui_button_create(_lv_xml_parser_state_t*, char const**) src/ui/components/ui_button.cpp:570:9'
    finish_run 999999 999
    run_gate
    [ "$status" -ne 0 ]
    contains 'exceeds the baseline ceiling' "$output"
}

# --- stackless leaks: capped per process, outside the run-wide sum ---------

no_stack_block() { # $1=bytes $2=objects
    printf 'Direct leak of %s byte(s) in %s object(s) allocated from:\n' "$1" "$2" >> "$LOG"
    frame 0 'malloc (helix-tests-asan+0x51186de) (BuildId: dead)'
    frame 1 'CRYPTO_zalloc (/lib/x86_64-linux-gnu/libcrypto.so.3+0x1b7fbd) (BuildId: beef)'
}

# One shard process: the ui_button leak of $1 bytes plus a libcrypto block of $2 bytes.
button_and_crypto_shard() { # $1=button bytes $2=crypto bytes
    leak_header
    printf 'Direct leak of %s byte(s) in 128 object(s) allocated from:\n' "$1" >> "$LOG"
    frame 0 'operator new(unsigned long) (helix-tests-asan+0x351a24d)'
    frame 1 'ui_button_create(_lv_xml_parser_state_t*, char const**) src/ui/components/ui_button.cpp:562:26'
    no_stack_block "$2" 10
    finish_run $(($1 + $2)) 138
}

@test "one process's stackless leak growing fails its per-process cap" {
    button_and_crypto_shard 7168 3936
    run python3 "$GATE" --write-baseline "$BASE" "$LOG"

    : > "$LOG"
    button_and_crypto_shard 7168 $((3936 + 5120))
    run_gate
    [ "$status" -ne 0 ] || fail "$output"
    [[ "$output" == *'per-process ceiling (3936)'* ]] || fail "$output"
}
