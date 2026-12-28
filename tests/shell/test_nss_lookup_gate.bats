#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

GATE="scripts/check_source_rules.py --rule nss-lookup"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/nss_lookup"
    mkdir -p "$FIXTURE_DIR"
}

# row STATUS SOURCE: run the rule over one file.
row() {
    printf '%b\n' "$2" > "$FIXTURE_DIR/site.cpp"
    run python3 $GATE "$FIXTURE_DIR/site.cpp"
    [ "$status" -eq "$1" ] || { echo "row '$2': status $status, want $1: $output"; return 1; }
    [ "$1" -eq 0 ] || [[ "$output" == *"NSS lookup outside include/safe_resolve.h"* ]] \
        || { echo "row '$2': wrong finding: $output"; return 1; }
}

@test "flags every NSS lookup" {
    row 1 'int f(const char* h, addrinfo** o) { return getaddrinfo(h, nullptr, nullptr, o); }'
    row 1 'int f(const char* h, addrinfo** o) { return ::getaddrinfo(h, nullptr, nullptr, o); }'
    row 1 'const passwd* f() { return ::getpwuid(::geteuid()); }'
    row 1 'hostent* f(const char* n) { return gethostbyname(n); }'
}
