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

@test "quiet on neighbors, prose, members, marked sites and the one resolver file" {
    row 0 'void f(addrinfo* ai, char* b, socklen_t n) {\n    getnameinfo(ai->ai_addr, ai->ai_addrlen, b, n, nullptr, 0, NI_NUMERICHOST);\n    freeaddrinfo(ai);\n}'
    row 0 '// getaddrinfo() is never called here\nconst char* kWhy = "getpwuid() would load NSS";'
    row 0 'void f(Resolver& r, Resolver* p) { r.getaddrinfo(host); p->getaddrinfo(host); }'
    row 0 '// NSS_OK: desktop-only tool\nint f(const char* h, addrinfo** o) { return getaddrinfo(h, nullptr, nullptr, o); }'
    grep -q "getaddrinfo(" include/safe_resolve.h \
        || fail "fixture premise broken: include/safe_resolve.h no longer calls getaddrinfo"
    run python3 $GATE include/safe_resolve.h
    [ "$status" -eq 0 ] || fail "include/safe_resolve.h must pass, got $status: $output"
}
