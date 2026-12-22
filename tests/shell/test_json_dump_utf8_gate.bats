#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the json-dump-utf8 rule of scripts/check_source_rules.py — the bare-.dump() save-path
# gate (prestonbrown/helixscreen#1493).
#
# nlohmann dumps with error_handler_t::strict by default, so a string holding
# bytes UTF-8 cannot decode makes serialization throw. On a save path that is
# either a terminated process or, behind a catch, a change the user made that
# quietly never reached disk. helix::json_util::safe_dump() replaces the
# offending bytes instead.
#
# Both halves of the contract are pinned here. The flagged shapes are the
# ways a document leaves this process — a stream write, an HTTP body and a
# socket send. The
# quiet ones matter just as much: a gate that fires on the correct form, on a
# log line, or on an annotated site is a gate somebody switches off.

GATE="scripts/check_source_rules.py --rule json-dump-utf8"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/json_dump_utf8"
    mkdir -p "$FIXTURE_DIR"
}

# Write $2 into $FIXTURE_DIR/$1.cpp and run the gate over that one file.
run_gate() {
    local name="$1" body="$2"
    printf '%s\n' "$body" > "$FIXTURE_DIR/$name.cpp"
    run python3 $GATE "$FIXTURE_DIR/$name.cpp"
    printf '%s\n' "$output" > "$FIXTURE_DIR/out.txt"
}

flagged() {
    grep -q "Bare .dump() on a save path" "$FIXTURE_DIR/out.txt" \
        || fail "expected the gate to flag this site, got: $(cat "$FIXTURE_DIR/out.txt")"
    [ "$status" -eq 1 ] || fail "expected exit 1 on a finding, got $status"
}

quiet() {
    refute_grep "Bare .dump() on a save path" "$FIXTURE_DIR/out.txt"
    [ "$status" -eq 0 ] || fail "expected exit 0 with no findings, got $status"
}

# shapes that must be CAUGHT

@test "flags a bare dump into a stream, a request body and a socket, at each site" {
    run_gate loud '
void save(const json& doc, const json& j) {
    out << doc.dump(2);
    ofs << j.dump();
    file << entries_to_json().dump(2);
    req->body = batch.dump();
    std::string body = payload.dump();
    ws.send(rpc.dump());
    client_->send(msg.dump());
}'
    flagged
    local line
    for line in 3 4 5 6 7 8 9; do
        contains "loud.cpp:$line:" "$output" || { echo "not flagged: line $line"; echo "$output"; return 1; }
    done
}

# -------------------------------------------- shapes that must stay SILENT

@test "safe_dump, log arguments, comments and the opt-out are quiet" {
    run_gate quiet_shapes '
void save(const json& doc, const json& flag, const json& status) {
    ofs << helix::json_util::safe_dump(doc, 2);
    req->body = helix::json_util::safe_dump(doc);
    ws.send(helix::json_util::safe_dump(doc));
    spdlog::trace("[Fan] status: {}", status.dump());
    spdlog::debug("[LED] {}", status["led"].dump().substr(0, 200));
    // out << doc.dump(2);
    ofs << flag.dump();  // JSON_DUMP_OK: fixed-shape flag, no free-form text
    // JSON_DUMP_OK: fixed-shape flag, no free-form text
    ofs << flag.dump();
}'
    quiet
}
