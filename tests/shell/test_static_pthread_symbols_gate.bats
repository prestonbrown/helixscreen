#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/check_static_pthread_symbols.sh fails a static glibc binary whose nm map
# lacks a pthread function libstdc++ reaches weakly, and mk/cross.mk names each one
# with -Wl,-u on such a target and runs the check at its `symbols` step (#2252).

load helpers

GATE="$BATS_TEST_DIRNAME/../../scripts/check_static_pthread_symbols.sh"

# An nm -nC map defining the pthread functions named, as `symbols` writes one.
write_map() {
    local map="$BATS_TEST_TMPDIR/helix-screen.sym" fn addr=1000
    : >"$map"
    printf '%08x T main\n' 4096 >>"$map"
    for fn in "$@"; do
        addr=$((addr + 16))
        printf '%08x T %s\n' "$addr" "$fn" >>"$map"
    done
    printf '%s\n' "$map"
}

@test "a map defining every required pthread function passes" {
    map=$(write_map pthread_rwlock_tryrdlock pthread_rwlock_trywrlock pthread_cond_destroy \
        pthread_join pthread_detach)
    run "$GATE" "$map"
    [ "$status" -eq 0 ] || fail "want 0, got $status: $output"
}

@test "a map without the shared_mutex try-lock functions fails and names them (#2252)" {
    map=$(write_map pthread_cond_destroy pthread_join pthread_detach pthread_rwlock_rdlock \
        pthread_rwlock_wrlock pthread_rwlock_unlock)
    run "$GATE" "$map"
    [ "$status" -eq 1 ] || fail "want 1, got $status: $output"
    contains "pthread_rwlock_tryrdlock" "$output"
    contains "pthread_rwlock_trywrlock" "$output"
    lacks "pthread_cond_destroy" "$output"
}

@test "a function the map names but does not define does not count" {
    map=$(write_map pthread_rwlock_trywrlock pthread_cond_destroy pthread_join pthread_detach)
    printf '         U pthread_rwlock_tryrdlock\n' >>"$map"
    run "$GATE" "$map"
    [ "$status" -eq 1 ] || fail "want 1, got $status: $output"
    contains "pthread_rwlock_tryrdlock" "$output"
}

@test "a missing or empty map is an error, not a pass" {
    run "$GATE" "$BATS_TEST_TMPDIR/none.sym"
    [ "$status" -eq 2 ] || fail "missing: want 2, got $status"
    : >"$BATS_TEST_TMPDIR/empty.sym"
    run "$GATE" "$BATS_TEST_TMPDIR/empty.sym"
    [ "$status" -eq 2 ] || fail "empty: want 2, got $status"
}

@test "the static glibc targets reference the pthread functions strongly and check their map" {
    local target
    for target in ad5m cc1; do
        run make_db PLATFORM_TARGET=$target
        printf '%s\n' "$output" | grep -Eq '^TARGET_LDFLAGS :?= .*-Wl,-u,pthread_rwlock_tryrdlock .*-Wl,-u,pthread_rwlock_trywrlock .*-Wl,-u,pthread_cond_destroy' ||
            fail "$target leaves the try-lock functions to weak references"
        printf '%s\n' "$output" | grep -Eq '^STATIC_PTHREAD_CHECK :?= yes$' || fail "$target skips the check"
        printf '%s\n' "$output" | grep -Fq 'scripts/check_static_pthread_symbols.sh $(TARGET).sym' ||
            fail "the symbols step never runs the check"
    done
}
