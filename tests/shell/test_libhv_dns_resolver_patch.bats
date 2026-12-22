#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The libhv DNS resolver fallback patch. A fully static glibc binary cannot reliably load the
# NSS modules getaddrinfo() needs (#700), so the patch adds a UDP resolver (base/dns_resolv.c)
# and calls it from ResolveAddr() in base/hsocket.c. The new files alone change nothing: the
# wiring is what matters, in the patch and in a patched tree.

load helpers

setup() {
    REPO_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
    PATCH="$REPO_ROOT/patches/libhv-dns-resolver-fallback.patch"
    HSOCKET="$REPO_ROOT/lib/libhv/base/hsocket.c"
    PATCHES_MK="$REPO_ROOT/mk/patches.mk"
    RULES_MK="$REPO_ROOT/mk/rules.mk"
}

@test "libhv.a is rebuilt when patches change (depends on PATCHES_STAMP)" {
    # hsocket.c is compiled only into libhv.a, so the archive must rebuild when a patch is
    # applied.
    grep -qE '^\$\(LIBHV_LIB\):[[:space:]]*\$\(PATCHES_STAMP\)' "$RULES_MK"
}

@test "patch wires the resolver into hsocket.c and keeps the ARM/MIPS fail-closed guard" {
    # Without the hsocket.c hunk the resolver is dead code; on 32-bit glibc, falling through
    # to getaddrinfo() can SIGSEGV.
    local want
    for want in base/hsocket.c dns_resolv_resolve __arm__ __mips__; do
        grep -q "$want" "$PATCH" || { echo "patch lacks: $want"; return 1; }
    done
}

@test "libhv working tree has the resolver wired into ResolveAddr" {
    # Any build applies patches; after that the wiring must be live in the tree.
    [ -f "$HSOCKET" ] || skip "libhv submodule not checked out"

    if grep -q 'dns_resolv_resolve' "$HSOCKET"; then
        return 0  # wiring present — patches applied, all good
    fi

    # The patch creates dns_resolv.c, so that file beside an unwired hsocket.c means a
    # half-applied tree; neither means an unpatched one.
    if [ -f "$REPO_ROOT/lib/libhv/base/dns_resolv.c" ]; then
        echo "half-applied: dns_resolv.c orphan present but hsocket.c not wired" >&2
        return 1
    fi
    skip "libhv working tree pristine (run 'make apply-patches' or a build first)"
}
