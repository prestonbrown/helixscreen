#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Regression tests for the libhv DNS resolver fallback patch.
#
# Why this exists: HelixScreen's embedded targets (AD5M, SonicPad, K1/K1C,
# MIPS, AD5X, CC1) ship FULLY-STATIC glibc binaries. A static glibc binary
# cannot reliably dlopen the NSS modules (libnss_dns/libnss_files) that
# getaddrinfo() needs at runtime — on glibc-version-mismatched devices it fails
# or SIGSEGVs (#700). patches/libhv-dns-resolver-fallback.patch wires a direct
# UDP DNS resolver into libhv's ResolveAddr() to bypass NSS entirely.
#
# The patch has THREE hunks: two NEW files (base/dns_resolv.{c,h}) plus a
# modification to base/hsocket.c (the wiring that actually CALLS the resolver).
# An earlier mk/patches.mk guard keyed application on the ABSENCE of
# dns_resolv.c. When a submodule reset reverted the tracked hsocket.c but left
# the untracked dns_resolv.c orphaned, the guard saw the orphan and concluded
# "already applied" — so it never re-wired hsocket.c. Every build since shipped
# binaries where the resolver was compiled but NEVER CALLED, silently breaking
# update checks, telemetry, and debug-bundle uploads on every static-glibc
# device. The unit tests (test_dns_resolver.cpp) exercise the resolver
# functions in isolation and so could not catch this — the gap was the wiring.
# These tests lock both the patch contents and the self-healing guard.

load helpers

setup() {
    REPO_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
    PATCH="$REPO_ROOT/patches/libhv-dns-resolver-fallback.patch"
    HSOCKET="$REPO_ROOT/lib/libhv/base/hsocket.c"
    PATCHES_MK="$REPO_ROOT/mk/patches.mk"
    RULES_MK="$REPO_ROOT/mk/rules.mk"
}

@test "libhv.a is rebuilt when patches change (depends on PATCHES_STAMP)" {
    # The resolver wiring lives in base/hsocket.c, which is compiled ONLY into
    # libhv.a. If the libhv.a build target has no prerequisite on the patch
    # stamp, the archive is built once and never rebuilt when a patch is
    # (re)applied — leaving a stale, pristine hsocket.o (resolver compiled into
    # the app but never CALLED → getaddrinfo() EAI_SYSTEM on static glibc). This
    # is dev-only (CI builds libhv.a fresh after patches), but it cost a full
    # debugging session. Lock the dependency.
    grep -qE '^\$\(LIBHV_LIB\):[[:space:]]*\$\(PATCHES_STAMP\)' "$RULES_MK"
}

@test "patch contains the hsocket.c wiring hunk, not only the new files" {
    # The integration hunk is the part that regressed; without it the resolver
    # source is dead code and the binary falls back to the crashy getaddrinfo().
    grep -q 'base/hsocket.c' "$PATCH"
    grep -q 'dns_resolv_resolve' "$PATCH"
}

@test "patch keeps the embedded ARM/MIPS fail-closed guard" {
    # On embedded 32-bit glibc, falling through to getaddrinfo() after a failed
    # UDP resolve can SIGSEGV inside gaih_inet. The patch must fail closed
    # (return -1) rather than call getaddrinfo() on those arches.
    grep -q '__arm__' "$PATCH"
    grep -q '__mips__' "$PATCH"
}

@test "libhv working tree has the resolver wired into ResolveAddr" {
    # Any build applies patches; after that the wiring must be live in the tree.
    [ -f "$HSOCKET" ] || skip "libhv submodule not checked out"

    if grep -q 'dns_resolv_resolve' "$HSOCKET"; then
        return 0  # wiring present — patches applied, all good
    fi

    # No wiring. Distinguish a legitimately unpatched tree (no build / no
    # apply-patches has run here — e.g. `bats tests/shell/` on a fresh clone)
    # from the actual #700 regression this guard exists to catch: an orphaned
    # dns_resolv.c left behind while hsocket.c reverted to pristine. The patch
    # CREATES dns_resolv.c, so its presence alongside an unwired hsocket.c is
    # the half-applied signature.
    if [ -f "$REPO_ROOT/lib/libhv/base/dns_resolv.c" ]; then
        echo "half-applied: dns_resolv.c orphan present but hsocket.c not wired" >&2
        return 1
    fi
    skip "libhv working tree pristine (run 'make apply-patches' or a build first)"
}

