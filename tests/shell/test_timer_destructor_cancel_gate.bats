#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_timer_destructor_cancel.py: a class that arms a
# raw lv_timer_t* member and cancels it somewhere must reach that cancel from
# its destructor, directly or through the methods it calls. Teardown that skips
# cleanup()/stop() otherwise leaves an armed timer holding a freed `this`.
# The transitive cases and the comment that only NAMES a cancelling method are
# the ones a looser or stricter gate would get wrong.

GATE="scripts/check_timer_destructor_cancel.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers
    FIX="${BATS_TEST_TMPDIR:-$(mktemp -d)}/timer_dtor"
    mkdir -p "$FIX"
}

run_gate() {
    printf '%s\n' "$2" > "$FIX/$1.cpp"
    run python3 "$GATE" --list "$FIX/$1.cpp"
}

# shapes that must be CAUGHT

@test "flags a timer cancelled only in cleanup()" {
    run_gate stop_only '
void Foo::start() { poll_timer_ = lv_timer_create(cb, 100, this); }
void Foo::cleanup() { lv_timer_delete(poll_timer_); poll_timer_ = nullptr; }
Foo::~Foo() {
    spdlog::debug("bye");
}'
    [ "$status" -eq 1 ]
    contains "Foo::poll_timer_" "$output"
    contains "not reachable from ~Foo()" "$output"
}

@test "flags a class that cancels its timer but defines no destructor here" {
    run_gate no_dtor '
void Bar::arm() { tick_timer_ = lv_timer_create(cb, 50, this); }
void Bar::stop() { helix::ui::lv_timer_cancel_safe(tick_timer_); }'
    [ "$status" -eq 1 ]
    contains "defines no destructor in this TU" "$output"
}

# idioms that must stay QUIET

