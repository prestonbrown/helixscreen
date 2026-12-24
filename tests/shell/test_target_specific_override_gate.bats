#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for scripts/check_target_specific_override.py - the gate requiring
# `override` on target-specific flag rules.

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
