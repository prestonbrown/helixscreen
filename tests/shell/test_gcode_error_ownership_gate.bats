#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_gcode_error_ownership.py - the gcode error
# report-ownership gate.
#
# IMoonrakerAPI::execute_gcode's trailing caller_surfaces_errors means "my
# on_error actually SHOWS a human something". Claiming it falsely makes
# MoonrakerRequestTracker record the rejection for cross-channel dedup, and
# GcodeErrorRouter then suppresses its own report of Klipper's `!!` broadcast -
# so a rejected macro is reported by NOBODY. That is invisible in review: the
# call site looks fully handled, because there IS an error callback. It just
# writes to a log no user reads.
#
# What the gate demands is honesty about the callback, not a particular value:
# caller_surfaces_errors=true on a callback that toasts passes exactly as well
# as =false on one that logs. Only an unexamined log-only claim fails.
#
# These tests pin BOTH halves. The silent cases matter as much as the loud ones
# - "callback only logs" is a heuristic, and a gate that fires on a legitimate
# UI-surfacing callback is a gate somebody switches off, after which it protects
# nothing at all.

GATE="scripts/check_gcode_error_ownership.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/gcode_ownership"
    mkdir -p "$FIXTURE_DIR"
}

# Write $2 into $FIXTURE_DIR/$1.cpp and run the gate over that one file.
run_gate() {
    local name="$1" body="$2"
    printf '%s\n' "$body" > "$FIXTURE_DIR/$name.cpp"
    run python3 "$GATE" "$FIXTURE_DIR/$name.cpp" --list
    printf '%s\n' "$output" > "$FIXTURE_DIR/out.txt"
}

flagged() {
    grep -q "claims the report" "$FIXTURE_DIR/out.txt" \
        || fail "expected the gate to flag this site, got: $(cat "$FIXTURE_DIR/out.txt")"
}

quiet() {
    refute_grep "claims the report" "$FIXTURE_DIR/out.txt"
}

# shapes that must be CAUGHT

@test "flags an error callback that only calls spdlog" {
    run_gate logs_only '
void Thing::go() {
    api_->execute_gcode(
        "AFC_UNLOAD LANE=1", []() {},
        [](const MoonrakerError& err) {
            spdlog::error("[Thing] unload failed: {}", err.message);
        },
        IMoonrakerAPI::kAmsOperationTimeoutMs);
}'
    flagged
}

@test "flags an empty error callback and a log-only one that also resets state" {
    run_gate unreported '
void Thing::go() {
    api_->execute_gcode("BOX_RESTORE_FAN", []() {}, [](const MoonrakerError&) {}, 5000);
}
void Thing::unload() {
    // Clearing internal state tells nobody why the operation stopped.
    api_->execute_gcode(
        "ACE_CHANGE_TOOL TOOL=-1", []() {},
        [this](const MoonrakerError& err) {
            spdlog::error("[ACE] unload failed: {}", err.message);
            system_info_.action = AmsAction::IDLE;
        },
        5000);
}'
    flagged
    [ "$(grep -c "unreported" "$FIXTURE_DIR/out.txt")" -eq 2 ] || fail "$output"
}

# shapes that must stay QUIET

@test "silent about a callback that logs AND raises a notification" {
    # The log line is deliberate: a callback with no spdlog at all is classified
    # as surfacing by falling through the log-only check, which would let this
    # pass without ever exercising the notification-marker path.
    run_gate notifies '
void Thing::go() {
    api_->execute_gcode(
        "LOAD_FILAMENT", []() {},
        [](const MoonrakerError& err) {
            spdlog::error("[Thing] load failed: {}", err.message);
            NOTIFY_ERROR(lv_tr("Failed to load filament: {}"), err.user_message());
        },
        5000);
}'
    quiet
}

@test "silent on explicit ownership, a null error callback and the ERROR_OWNERSHIP_OK escape hatch" {
    run_gate quiet_shapes '
void Thing::explicit_false() {
    api_->execute_gcode(
        "AFC_UNLOAD LANE=1", []() {},
        [](const MoonrakerError& err) {
            spdlog::error("[Thing] unload failed: {}", err.message);
        },
        5000, /*silent=*/false, /*on_queued=*/nullptr, /*caller_surfaces_errors=*/false);
}
void Thing::null_callback() {
    api_->execute_gcode("M107", nullptr, nullptr, 5000);
}
void Thing::annotated() {
    // ERROR_OWNERSHIP_OK: best-effort unwind; a failure here is expected.
    api_->execute_gcode(
        "RESTORE_GCODE_STATE NAME=x", []() {},
        [](const MoonrakerError&) {}, 5000);
}'
    quiet
}
