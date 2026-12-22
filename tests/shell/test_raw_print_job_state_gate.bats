#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the raw-print-state rule of scripts/check_source_rules.py: every read of the raw
# print wire (PrintJobState::PRINTING/PAUSED/STANDBY, get_print_job_state(),
# get_print_state_enum_subject()) carries `// RAW_PRINT_STATE_OK: <reason>`
# within the lines above it. The gate does not forbid the wire, only reading it
# silently, so the quiet cases (terminal states, comments, a marked switch, the
# derivation layer) matter as much as the loud ones.

GATE="scripts/check_source_rules.py"
RULE="--rule raw-print-state"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers
    FIX="${BATS_TEST_TMPDIR:-$(mktemp -d)}/raw_print_state"
    mkdir -p "$FIX"
}

# row STATUS SOURCE [EXPECTED]: run the rule over one file.
row() {
    printf '%b\n' "$2" > "$FIX/site.cpp"
    run python3 "$GATE" $RULE "$FIX/site.cpp"
    [ "$status" -eq "$1" ] && [[ "$output" == *"${3-}"* ]] \
        || { echo "row '$2': status $status, want $1 ${3-}: $output"; return 1; }
}

@test "flags unmarked raw reads, grouping adjacent ones" {
    local mark='// RAW_PRINT_STATE_OK: reason' far
    far=$(printf 'int x = 0;\\n%.0s' $(seq 12))
    row 1 'bool f(S s) {\n    return s.get_print_job_state() == PrintJobState::PRINTING;\n}' "site.cpp:2:"
    row 1 'observe(state.get_print_state_enum_subject(), this);' "get_print_state_enum_subject"
    # The marker reaches twelve lines down and no further.
    row 1 "$mark\n${far}bool p = s == PrintJobState::PAUSED;"
    row 1 'bool a = s == PrintJobState::STANDBY;\nint b1;\nint b2;\nint b3;\nint b4;\nint b5;\nint b6;\nbool c = s == PrintJobState::PAUSED;' "2 > 0"
    row 1 'bool a = s == PrintJobState::PRINTING ||\n         s == PrintJobState::PAUSED;' "1 > 0"
    run python3 "$GATE" $RULE --max-allowed=1 "$FIX/site.cpp"
    [ "$status" -eq 0 ]
}

@test "quiet on marked reads, terminal states, comments and the derivation layer" {
    local mark='// RAW_PRINT_STATE_OK: reason' near
    near=$(printf 'int x = 0;\\n%.0s' $(seq 11))
    row 0 "$mark\n${near}bool p = s == PrintJobState::PAUSED;"
    row 0 "$mark\nswitch (st) {\ncase PrintJobState::PRINTING: return 1;\ncase PrintJobState::PAUSED: return 2;\ncase PrintJobState::STANDBY: return 3;\n}"
    row 0 'bool done = st == PrintJobState::COMPLETE || st == PrintJobState::CANCELLED ||\n            st == PrintJobState::ERROR;'
    row 0 '// Reads PrintJobState::PRINTING via get_print_job_state().\nbool b = job_holds_machine(lifecycle);'
    run python3 -c 'import sys
sys.path.insert(0, "scripts")
import check_source_rules as g
f = g.SCRIPT_ROOT / "src/printer/print_lifecycle_state.cpp"
assert f.exists(), f
print(len(g.raw_print_state_sites(g.SCRIPT_ROOT, [f])))'
    [ "$status" -eq 0 ]
    [ "$output" = "0" ]
    grep -q -- '--rule raw-print-state' scripts/qc/decl_ui.sh
}
