#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/lib/mem_available.sh: MemAvailable, bounded by the cgroup's memory
# limit, read from fixture files so no test depends on the host it runs on.

load helpers
bats_require_minimum_version 1.5.0

LIB="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)/scripts/lib/mem_available.sh"
CLAIM="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)/scripts/helix-claim"

setup() {
    export HELIX_MEMINFO="$BATS_TEST_TMPDIR/meminfo"
    export HELIX_CGROUP_ROOT="$BATS_TEST_TMPDIR/cgroup"
    mkdir -p "$HELIX_CGROUP_ROOT"
}

# meminfo KB: the host has KB available.
meminfo() { printf 'MemTotal:       263000000 kB\nMemAvailable:   %s kB\n' "$1" > "$HELIX_MEMINFO"; }
# cgroup MAX ANON: a limit of MAX bytes ("max" for none) holding ANON bytes.
cgroup() {
    printf '%s\n' "$1" > "$HELIX_CGROUP_ROOT/memory.max"
    printf 'anon %s\nfile 900000000000\nshmem 0\n' "$2" > "$HELIX_CGROUP_ROOT/memory.stat"
}
available() { sh -c '. "$1" && helix_mem_available_kb' _ "$LIB"; }

@test "a limit smaller than the host's memory bounds the answer, less what the cgroup holds" {
    meminfo 167000000
    cgroup 103079215104 14000000000
    run available
    [ "$output" = "$(( (103079215104 - 14000000000) / 1024 ))" ]
}

@test "a host with less free memory than the limit allows answers with the host's figure" {
    meminfo 2000000
    cgroup 103079215104 0
    run available
    [ "$output" = "2000000" ]
}

