#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the nss-lookup rule of scripts/check_source_rules.py. The armv7
# build links glibc statically, and any NSS lookup there dlopens the host's
# libnss_*.so with the host's own libc; on a host glibc that differs from the
# toolchain's, dlopen asserts and the process aborts. include/safe_resolve.h is the
# one file allowed to ask NSS.
#
# Both halves are pinned: the lookups it must flag, and the neighbours it must stay
# quiet about (freeaddrinfo/getnameinfo, comments, strings, the marker, the one
# allowed file). A gate that fires on those gets switched off.

GATE="scripts/check_source_rules.py --rule nss-lookup"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/nss_lookup"
    mkdir -p "$FIXTURE_DIR"
}

run_gate() {
    local name="$1" body="$2"
    printf '%s\n' "$body" > "$FIXTURE_DIR/$name.cpp"
    run python3 $GATE "$FIXTURE_DIR/$name.cpp"
    printf '%s\n' "$output" > "$FIXTURE_DIR/out.txt"
}

flagged() {
    grep -q "NSS lookup outside include/safe_resolve.h" "$FIXTURE_DIR/out.txt" \
        || fail "expected the gate to flag this site, got: $(cat "$FIXTURE_DIR/out.txt")"
    [ "$status" -eq 1 ] || fail "expected exit 1 on a finding, got $status"
}

quiet() {
    refute_grep "NSS lookup outside include/safe_resolve.h" "$FIXTURE_DIR/out.txt"
    [ "$status" -eq 0 ] || fail "expected exit 0 with no findings, got $status"
}

# ------------------------------------------------ shapes that must be CAUGHT

@test "flags getaddrinfo of a name" {
    run_gate getaddrinfo '
int f(const char* host, addrinfo** out) {
    return getaddrinfo(host, nullptr, nullptr, out);
}'
    flagged
}

@test "flags a global-qualified getaddrinfo" {
    run_gate qualified '
int f(const char* host, addrinfo** out) {
    return ::getaddrinfo(host, nullptr, nullptr, out);
}'
    flagged
}

@test "flags getpwuid for the current user" {
    run_gate getpwuid '
const char* f() {
    const passwd* pw = ::getpwuid(::geteuid());
    return pw ? pw->pw_name : "";
}'
    flagged
}

@test "flags gethostbyname" {
    run_gate gethostbyname '
hostent* f(const char* n) { return gethostbyname(n); }'
    flagged
}

# ------------------------------------------------ shapes that must stay QUIET

@test "quiet on freeaddrinfo and a numeric getnameinfo" {
    run_gate neighbours '
void f(addrinfo* ai, char* buf, socklen_t n) {
    getnameinfo(ai->ai_addr, ai->ai_addrlen, buf, n, nullptr, 0, NI_NUMERICHOST);
    freeaddrinfo(ai);
}'
    quiet
}

@test "quiet on a lookup named in a comment or a string" {
    run_gate prose '
// getaddrinfo() is never called here
const char* kWhy = "getpwuid() would load NSS";'
    quiet
}

@test "quiet on a member function that shares the name" {
    run_gate member '
void f(Resolver& r, Resolver* p) {
    r.getaddrinfo(host);
    p->getaddrinfo(host);
}'
    quiet
}

@test "quiet on a marked site" {
    run_gate marked '
int f(const char* host, addrinfo** out) {
    // NSS_OK: desktop-only tool, never built for a static target
    return getaddrinfo(host, nullptr, nullptr, out);
}'
    quiet
}

@test "the tree's one resolver file is allowed its lookups" {
    run python3 $GATE include/safe_resolve.h
    [ "$status" -eq 0 ] || fail "include/safe_resolve.h must pass, got $status: $output"
    grep -q "getaddrinfo(" include/safe_resolve.h \
        || fail "fixture premise broken: include/safe_resolve.h no longer calls getaddrinfo"
}
