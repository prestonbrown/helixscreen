#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/qc/copyright.sh: every .cpp/.c/.h/.mm under src/ and
# include/ carries the GPL SPDX line within its first three lines. The file runs
# inline when sourced and leaves its verdict in EXIT_CODE, so each case sources
# it in a scratch tree.

load helpers

setup() {
    REPO="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
    ROOT="$BATS_TEST_TMPDIR/tree"
    mkdir -p "$ROOT/src/ui" "$ROOT/include"
}

# run_gate: sources the gate in the scratch tree and prints its EXIT_CODE last.
run_gate() {
    run bash -c 'cd "$1" && STAGED_ONLY=false EXIT_CODE=0 && . "$2/scripts/qc/_lib.sh" && . "$2/scripts/qc/copyright.sh" && echo "EXIT_CODE=$EXIT_CODE"' \
        _ "$ROOT" "$REPO"
}

@test "a source file with no SPDX line is reported and fails the run" {
    printf '// SPDX-License-Identifier: GPL-3.0-or-later\nint a;\n' > "$ROOT/src/ui/ok.cpp"
    printf 'int b;\n' > "$ROOT/src/ui/bare.cpp"
    printf '#pragma once\n' > "$ROOT/include/bare.h"
    run_gate
    contains "Missing GPL v3 header: src/ui/bare.cpp" "$output"
    contains "Missing GPL v3 header: include/bare.h" "$output"
    [ "${output#*Missing GPL v3 header: src/ui/ok.cpp}" = "$output" ]
    contains "EXIT_CODE=1" "$output"
}

