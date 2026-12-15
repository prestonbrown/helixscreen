#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# platform_place_service in hooks-snapmaker-u1.sh (prestonbrown/helixscreen#2326).
#
# The U1 caps its services with cgroup v2 memory limits, and a process inherits
# its parent's cgroup. A HelixScreen start run by a capped service (PAXX's
# firmware-config, 64M) would put the app under that service's limit, so the
# init script's shell moves itself to the root cgroup, where boot starts it.
# The cgroup tree and /proc are fixtures: the hook writes the shell's pid into
# the root cgroup.procs, and the test reads back what it wrote.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
HOOK="$WORKTREE_ROOT/assets/config/platform/hooks-snapmaker-u1.sh"

setup() {
    load helpers
    export HELIX_CGROUP_ROOT="$BATS_TEST_TMPDIR/cgroup"
    export HELIX_PROC_ROOT="$BATS_TEST_TMPDIR/proc"
    export LOGFILE="$BATS_TEST_TMPDIR/launcher.log"
    mkdir -p "$HELIX_CGROUP_ROOT/ext/firmware-config" "$HELIX_PROC_ROOT"
    : > "$HELIX_CGROUP_ROOT/cgroup.procs"
    echo 67108864 > "$HELIX_CGROUP_ROOT/ext/firmware-config/memory.max"
}

# Run the hook in a shell whose /proc/<pid>/cgroup holds the lines "$@", as the
# init script does. The shell prints its pid first, then whatever the hook says.
place_from() {
    run sh -c '
        hook=$1; shift
        mkdir -p "$HELIX_PROC_ROOT/$$"
        printf "%s\n" "$@" > "$HELIX_PROC_ROOT/$$/cgroup"
        echo "pid=$$"
        . "$hook"
        platform_place_service
        echo after
    ' _ "$HOOK" "$@"
    shell_pid=${lines[0]#pid=}
}

@test "a start from a capped service cgroup moves the init shell to the root cgroup" {
    place_from "0::/ext/firmware-config"
    [ "$status" -eq 0 ]
    [ "$(cat "$HELIX_CGROUP_ROOT/cgroup.procs")" = "$shell_pid" ]
    contains "Left cgroup /ext/firmware-config (memory.max 67108864)" "$output"
    grep -q '\[helix-init\] Left cgroup /ext/firmware-config (memory.max 67108864)' "$LOGFILE"
}

@test "a start already in the root cgroup moves nothing and says nothing" {
    place_from "0::/"
    [ "$status" -eq 0 ]
    [ ! -s "$HELIX_CGROUP_ROOT/cgroup.procs" ]
    [ "${#lines[@]}" -eq 2 ]
    [ ! -e "$LOGFILE" ]
}

@test "a cgroup v1 host has no unified line: nothing is moved" {
    place_from "4:memory:/apps" "1:name=systemd:/"
    [ "$status" -eq 0 ]
    [ ! -s "$HELIX_CGROUP_ROOT/cgroup.procs" ]
}

@test "no cgroup v2 mount: nothing is moved and the start goes on" {
    rm "$HELIX_CGROUP_ROOT/cgroup.procs"
    place_from "0::/ext/firmware-config"
    [ "$status" -eq 0 ]
    [ ! -e "$HELIX_CGROUP_ROOT/cgroup.procs" ]
    [ "${#lines[@]}" -eq 2 ]
}

@test "a refused move is logged and the start goes on" {
    rm "$HELIX_CGROUP_ROOT/cgroup.procs"
    ln -s /dev/full "$HELIX_CGROUP_ROOT/cgroup.procs"
    place_from "0::/ext/firmware-config"
    [ "$status" -eq 0 ]
    contains "Could not leave cgroup /ext/firmware-config" "$output"
    [ "${lines[${#lines[@]}-1]}" = after ]
}
