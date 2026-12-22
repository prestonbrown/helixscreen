#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_target_specific_override.py - the gate requiring
# `override` on target-specific flag rules.
#
# GNU make discards makefile assignments to a variable that came from the
# command line unless the assignment says `override`, and the sanitizer targets
# re-invoke make with CXXFLAGS and LDFLAGS as command-line variables. A rule
# without the keyword therefore compiles its object without the flag under
# test-asan and test-tsan, while the rule sits in the makefile looking correct.
#
# The quiet half carries the weight here. Makefiles are dense with colons and
# with assignments to these same variables, so a gate that fired on plain global
# flags, on recipe lines, or on the `override` form it is asking for would be red
# constantly and would get switched off.

load helpers

GATE="scripts/check_target_specific_override.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/tree"
    mkdir -p "$ROOT/mk"
    : > "$ROOT/Makefile"
}

run_gate() {
    run python3 "$GATE" --repo-root "$ROOT"
}

write_mk() {
    printf '%s\n' "$1" > "$ROOT/mk/a.mk"
}

# the quiet half

# the catch half

@test "flags a target-specific CXXFLAGS rule without override" {
    write_mk '$(OBJ_DIR)/rendering/gcode_data_source.o: CXXFLAGS += -D_FILE_OFFSET_BITS=64'
    run_gate
    [ "$status" -eq 1 ]
    contains "without \`override\`" "$output"
    [[ "$output" == *"gcode_data_source.o"* ]]
}

@test "flags LDFLAGS and CPPFLAGS, not just CXXFLAGS" {
    write_mk '$(BIN): LDFLAGS += -lfoo'
    run_gate
    [ "$status" -eq 1 ]
    contains "LDFLAGS" "$output"

    write_mk '$(OBJ_DIR)/foo.o: CPPFLAGS += -DBAR'
    run_gate
    [ "$status" -eq 1 ]
    [[ "$output" == *"CPPFLAGS"* ]]
}

