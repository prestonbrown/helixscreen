#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_asan_leaks.py — the at-exit LeakSanitizer ratchet
# (#1279).
#
# The gate's hard problem is that a leak origin is spelled differently by every
# symbolizer, and only one spelling can be in the baseline. GCC and clang differ
# in FOUR ways on the same frame:
#
#   gcc:    void ns::func<Arg, {lambda(Arg*)#1}>(...)     /abs/or/rel/path.cpp:339
#   clang:  RetType ns::func<Arg, ns::site()::$_3>(...)   /abs/checkout/path.cpp:339:17
#
# (return types, lambda spellings, file:line:column, absolute paths). The nightly
# runs clang; a developer's `make test-asan` may run either. The 2026-08-16
# nightly failed on all 23 origins at once because the baseline held only one
# compiler's spelling — the gate could never match its own baseline in CI.
#
# These tests pin the property whose absence broke the nightly: the same leak
# site, symbolized by either compiler, is ONE key.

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

# A ui_button_create leak spelled the clang/CI way: absolute checkout path with
# tests/unit/../../ collapsed by normpath, file:line:COLUMN, (anonymous
# namespace):: prefix. The ui_button leak from the real 2026-08-18 nightly.
clang_ui_button_log() {
    leak_header
    printf 'Direct leak of 7168 byte(s) in 128 object(s) allocated from:\n' >> "$LOG"
    frame 0 'operator new(unsigned long) (/home/runner/work/helixscreen/helixscreen/build/bin/helix-tests-asan+0x351a24d) (BuildId: dead)'
    frame 1 '(anonymous namespace)::ui_button_create(_lv_xml_parser_state_t*, char const**) /home/runner/work/helixscreen/helixscreen/tests/unit/../../src/ui/components/ui_button.cpp:562:26'
    frame 2 'view_start_element_handler /home/runner/work/helixscreen/helixscreen/lib/helix-xml/src/xml/lv_xml.c:2323:23'
    finish_run 7168 128
}

# The same leak spelled the gcc way: return type only on templates, no column,
# {lambda(...)#n} template tails, absolute home path.
gcc_ui_button_log() {
    leak_header
    printf 'Direct leak of 7168 byte(s) in 128 object(s) allocated from:\n' >> "$LOG"
    frame 0 'operator new(unsigned long) ../../../../src/libsanitizer/asan/asan_new_delete.cpp:95'
    frame 1 'ui_button_create(_lv_xml_parser_state_t*, char const**) /home/pbrown/Code/Printing/helixscreen/src/ui/components/ui_button.cpp:568'
    frame 2 'view_start_element_handler /home/pbrown/Code/Printing/helixscreen/lib/helix-xml/src/xml/lv_xml.c:2401'
    finish_run 7168 128
}

# --- one site, two compilers, one key ---------------------------------------

@test "a baseline written from clang frames accepts the gcc spelling of the same leaks" {
    clang_ui_button_log
    run python3 "$GATE" --write-baseline "$BASE" "$LOG"
    [ "$status" -eq 0 ]
    grep -q '^src/ui/components/ui_button\.cpp::ui_button_create$' "$BASE"

    : > "$LOG"
    gcc_ui_button_log
    run_gate
    [ "$status" -eq 0 ]
    [[ "$output" == *'no new origins'* ]]
}

@test "a baseline written from gcc frames accepts the clang spelling of the same leaks" {
    gcc_ui_button_log
    run python3 "$GATE" --write-baseline "$BASE" "$LOG"

    : > "$LOG"
    clang_ui_button_log
    run_gate
    [ "$status" -eq 0 ]
}

# --- what must still fail ---------------------------------------------------

@test "a genuinely new origin fails" {
    gcc_ui_button_log
    run python3 "$GATE" --write-baseline "$BASE" "$LOG"

    : > "$LOG"
    leak_header
    printf 'Direct leak of 144 byte(s) in 2 object(s) allocated from:\n' >> "$LOG"
    frame 0 'operator new(unsigned long) (helix-tests-asan+0x351a24d)'
    frame 1 'ui_split_button_create(_lv_xml_parser_state_t*, char const**) src/ui/components/ui_split_button.cpp:435:18'
    finish_run 144 2
    run_gate
    [ "$status" -ne 0 ]
    [[ "$output" == *'ui_split_button_create'* ]]
}

@test "an already-baselined origin leaking more fails on the ceilings" {
    clang_ui_button_log
    run python3 "$GATE" --write-baseline "$BASE" "$LOG"

    : > "$LOG"
    leak_header
    printf 'Direct leak of 999999 byte(s) in 999 object(s) allocated from:\n' >> "$LOG"
    frame 0 'operator new(unsigned long) (helix-tests-asan+0x351a24d)'
    frame 1 '(anonymous namespace)::ui_button_create(_lv_xml_parser_state_t*, char const**) src/ui/components/ui_button.cpp:570:9'
    finish_run 999999 999
    run_gate
    [ "$status" -ne 0 ]
    [[ "$output" == *'exceeds the baseline ceiling'* ]]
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

crypto_only_shard() { # $1=crypto bytes
    leak_header
    no_stack_block "$1" 10
    finish_run "$1" 10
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

# --- parser safety rails ----------------------------------------------------

