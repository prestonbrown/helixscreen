#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the print-state-cast rule of scripts/check_source_rules.py - the print-enum hand-cast
# gate.
#
# lv_subject_get_int() returns int, so a static_cast into PrintState or
# PrintJobState compiles against whichever subject the author happened to
# name - and the two enums share no numbering past index 0 (STANDBY=0
# PRINTING=1 PAUSED=2 COMPLETE=3 vs Idle=0 Preparing=1 Printing=2 Paused=3),
# so a COMPLETE job reads back Paused and a PRINTING one Preparing. That
# exact mistake shipped twice while migrating guards onto the lifecycle, and
# was invisible both times until a test caught it.
#
# Both halves of the contract are pinned here. The loud cases matter because
# the gate's search was line-oriented until 2026-08-29 while every real site
# wraps its cast across the line break - it reported 0 hand-casts while
# wrapped sites existed. The silent cases matter as much: a gate that fires
# on the typed accessors, or on an annotated read, is a gate somebody
# switches off, after which it protects nothing at all.

GATE="scripts/check_source_rules.py --rule print-state-cast"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/print_state_cast"
    mkdir -p "$FIXTURE_DIR"
}

# row SITES SOURCE: run the rule over one file and count the sites it reports.
row() {
    printf '%b\n' "$2" > "$FIXTURE_DIR/site.cpp"
    run python3 $GATE "$FIXTURE_DIR/site.cpp"
    local found
    found=$(grep -cE "^  [^ ]+:[0-9]+: " <<<"$output" || true)
    [ "$found" -eq "$1" ] || { echo "row '$2': $found sites, want $1: $output"; return 1; }
    [ "$1" -eq 0 ] || [[ "$output" == *"Hand-cast of an lv_subject int"* ]] \
        || { echo "row '$2': wrong finding: $output"; return 1; }
}

@test "flags a hand-cast in every layout, once" {
    local life='static_cast<PrintState>(' job='static_cast<PrintJobState>('
    local read='lv_subject_get_int(ps.get_print_lifecycle_subject()));'
    local wire='lv_subject_get_int(ps.get_print_state_enum_subject()));'
    row 1 "auto a = $life$read"
    row 1 "auto a = $life\n    $read"
    row 1 "auto a = $job\n    $wire"
    row 1 "auto a = $job\n    // RAW_PRINT_STATE_OK: terminal outcome\n    // second comment line\n    $wire"
    row 1 "handler(p, static_cast<PrintState>(state_int));"
    row 1 "handler(p, $life\n    derived_int));"
}

@test "quiet on typed accessors, other casts, the marker and reads past the window" {
    local read='lv_subject_get_int(ps.get_print_lifecycle_subject()));'
    row 0 'return job_holds_machine(ps.get_print_lifecycle());'
    row 0 'return ps.get_print_job_state() == PrintJobState::PRINTING;'
    row 0 'return static_cast<int>(v * 100.0f);'
    row 0 "// PRINT_STATE_CAST_OK: no typed accessor\n// for the previous lifecycle\nauto a = static_cast<PrintState>(\n    $read"
    row 0 "auto a = static_cast<PrintState>(\n\n\n\n    $read"
}
