#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_subscription_null_safety.py rule 2 — the
# uncatchable const nlohmann::json operator[] gate.

GATE="scripts/check_subscription_null_safety.py"

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/const_subscript"
    mkdir -p "$FIXTURE_DIR"
}

# Write $2 into a fixture .cpp and run rule 2 over it alone.

@test "rule2 flags every unguarded read shape and names it" {
    printf '%s\n' '
void a(const nlohmann::json& response) {
    const auto& settings = response["result"]["status"];
}
void b(const nlohmann::json& reply) {
    if (!reply.contains("result"))
        return;
    const auto& s = reply["result"]["status"]["configfile"];
}
void c(const nlohmann::json& msg) {
    if (!msg.contains("params"))
        return;
    const auto& p = msg["params"][0];
}' > "$FIXTURE_DIR/param.cpp"
    # The non-mutable lambda makes the capture const, with no `const` in the file.
    printf '%s\n' '
void f() {
    tok.defer("t", [this, resp = std::move(resp)]() {
        auto& s = resp["result"]["status"];
    });
}' > "$FIXTURE_DIR/capture.cpp"
    run python3 "$GATE" --rule 2 "$FIXTURE_DIR/param.cpp" "$FIXTURE_DIR/capture.cpp"
    [ "$status" -eq 1 ]
    # A proven level is not the one reported: reply.result["status"].
    local want
    for want in 'response["result"]' 'reply.result["status"]' 'msg["params"][0]' 'resp["result"]'; do
        contains "$want" "$output" || { echo "not flagged: $want"; echo "$output"; return 1; }
    done
}
