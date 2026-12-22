#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_subscription_null_safety.py rule 2 — the
# uncatchable const nlohmann::json operator[] gate.
#
# Rule 2 exists because NDEBUG is never defined in this build, so nlohmann's
# JSON_ASSERT is a live assert(): reading a missing key through the CONST
# operator[] overload is a SIGABRT (exit 134), not a catchable throw. The
# canonical shape is a non-mutable lambda capturing the response by value —
# which makes the capture const — followed by an unguarded subscript chain.
#
# These tests pin the gate's behaviour on both the shape it must catch and the
# guard idioms already used throughout the codebase, which it must NOT flag. A
# gate that fires on the negative cases below would be noise on every commit.

GATE="scripts/check_subscription_null_safety.py"

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/const_subscript"
    mkdir -p "$FIXTURE_DIR"
}

# Write $2 into a fixture .cpp and run rule 2 over it alone.
run_gate() {
    local name="$1" body="$2"
    printf '%s\n' "$body" > "$FIXTURE_DIR/$name.cpp"
    run python3 "$GATE" --rule 2 "$FIXTURE_DIR/$name.cpp"
}

# the shape that actually kills the app

@test "rule2 flags an unguarded chain in a non-mutable lambda" {
    run_gate abort_chain '
void f() {
    token.defer("tag", [this, response = std::move(response)]() {
        const auto& settings = response["result"]["status"]["configfile"]["settings"];
        apply(settings);
    });
}'
    [ "$status" -eq 1 ]
    [[ "$output" == *'response["result"]'* ]]
}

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

# guard idioms already used in the tree, which must stay silent

@test "rule2 accepts every guard idiom, non-const access, the opt-out, literals and comments" {
    run_gate quiet '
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
}'
    [ "$status" -eq 0 ] || fail "$output"
}

# --staged-only content
#
# --staged-only picks its file SET from `git diff --cached`, but must read
# each file's STAGED content (the index blob), not the working tree. Stage a
# violation and then revert the working file to something clean, and a gate
# that reads the working tree reports nothing while the bad blob commits.
# Both rules share one collect_files() implementation, so one repo covers both.

GATE_ABS="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)/scripts/check_subscription_null_safety.py"

setup_tmp_repo() {
    TMP_REPO="$(mktemp -d "${BATS_TEST_TMPDIR:-${BATS_TMPDIR:-/tmp}}/null-safety-XXXXXX")"
    cd "$TMP_REPO" || return 1
    git init -q
    git config user.email "test@example.com"
    git config user.name "Test"
    mkdir -p src/printer
    printf 'void PrinterState::update_from_status(const json& j) {\n    int x = 0;\n}\n' \
        > src/printer/foo.cpp
    git add -A && git commit -qm base
}

@test "rule 1 --staged-only catches a violation in the STAGED blob, not a reverted working file" {
    setup_tmp_repo
    printf 'void PrinterState::update_from_status(const json& j) {\n    int x = j["temp"].get<int>();\n}\n' \
        > src/printer/foo.cpp
    git add src/printer/foo.cpp
    printf 'void PrinterState::update_from_status(const json& j) {\n    int x = 0;\n}\n' \
        > src/printer/foo.cpp
    run python3 "$GATE_ABS" --staged-only --rule 1 --max-allowed 0
    [ "$status" -eq 1 ]
    [[ "$output" == *'exceeds baseline'* ]]
}
