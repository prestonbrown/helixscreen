#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_l081_anti_pattern.py — the L081 bg-thread gate.

GATE="scripts/check_l081_anti_pattern.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/l081_gate"
    mkdir -p "$FIXTURE_DIR"
}

# Write $1 into a fixture .cpp and run the gate over that file alone.
run_gate() {
    printf '%s\n' "$1" > "$FIXTURE_DIR/case.cpp"
    run python3 "$GATE" "$FIXTURE_DIR/case.cpp"
}

@test "flags a bg expired() check followed by defer (redundant guard)" {
    run_gate 'void A::f() {
    auto token = lifetime_.token();
    api_->go([this, token]() {
        if (token.expired())
            return;
        token.defer([this]() { apply(); });
    });
}'
    [ "$status" -eq 1 ]
    [[ "$output" == *'redundant'* ]]
}

@test "flags a guard before a later helper call, a braced guard, and a loop before the defer" {
    run_gate 'void W::helper() {
    api_->timelapse().get_settings(
        [this, tok](const Settings&) {
            if (tok.expired() || !wizard_active_)
                return;
            tok.defer([this]() { done(); });
        });
}
void W::braced() {
    api_->go([this, tok]() {
        if (tok.expired()) {
            return;
        }
        scan_in_flight_ = false;
    });
}
void W::loop() {
    api->get_devices([this, token, wanted](const std::vector<Dev>& devices) {
        if (token.expired())
            return;
        bool any_on = false;
        for (const auto& dev : devices) {
            if (wanted.count(dev.name) > 0) {
                any_on = true;
            }
        }
        token.defer("W::f", [this, any_on]() { show(any_on); });
    });
}'
    [ "$status" -eq 1 ]
    local want
    for want in 'case.cpp:4: L081 Mechanism C (redundant guard)' 'case.cpp:11: L081 Mechanism C:' \
        'case.cpp:19: L081 Mechanism C (redundant guard)'; do
        contains "$want" "$output" || { echo "not flagged: $want"; echo "$output"; return 1; }
    done
}
