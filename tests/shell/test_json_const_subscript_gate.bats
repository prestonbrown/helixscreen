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

@test "rule2 accepts every guard idiom, non-const access, the opt-out, literals and comments" {
    printf '%s\n' '
void early(const nlohmann::json& response) {
    if (!response.contains("result") || !response["result"].contains("status") ||
        !response["result"]["status"].contains("configfile")) {
        return;
    }
    const auto& s = response["result"]["status"]["configfile"];
}
void conjunction(const nlohmann::json& response) {
    if (response.contains("result") && response["result"].contains("status")) {
        const auto& status = response["result"]["status"];
    }
}
void params(const nlohmann::json& msg) {
    if (!msg.contains("params") || !msg["params"].is_array() || msg["params"].empty())
        return;
    const auto& p = msg["params"][0];
}
void dynamic(const nlohmann::json& event, const char* key) {
    if (event.contains("app") && event["app"].contains(key) &&
        event["app"][key].is_string()) {
        use(event["app"][key].get<std::string>());
    }
}
void mutable_capture() {
    token.defer("tag", [this, response = std::move(response)]() mutable {
        auto& settings = response["result"]["status"];
    });
}
void by_reference(nlohmann::json& response) {
    call([&response]() {
        auto& s = response["result"]["status"];
    });
}
nlohmann::json write(const nlohmann::json& other) {
    nlohmann::json j;
    j["lane"] = 1;
    j["color"] = "red";
    return j;
}
int parse(const nlohmann::json& json) {
    return json.value("v", 0);
}
nlohmann::json sibling() {
    nlohmann::json json;
    json["version"] = 1;
    return json;
}
void opted_out(const nlohmann::json& response) {
    const auto& s = response["result"]["status"]; // JSON_CONST_OK: built above
}
void literals(const nlohmann::json& response) {
    if (!response.contains("result"))
        return;
    log("{ [not code] }", response["result"]);
}
void commented(const nlohmann::json& response) {
    // const auto& s = response["result"]["status"]["configfile"];
    /* const auto& t = response["a"]["b"]; */
    use(response);
}' > "$FIXTURE_DIR/quiet.cpp"
    run python3 "$GATE" --rule 2 "$FIXTURE_DIR/quiet.cpp"
    [ "$status" -eq 0 ] || fail "$output"
}

