#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The build lock: flock(1) on a file beside the tree, one per object directory
# and one per binary (mk/build-lock.mk names them).
#
#   scripts/build-lock.sh exec exclusive|shared FILE WHAT -- CMD...
#       take the lock, then exec CMD, which keeps it
#   . scripts/build-lock.sh; build_lock_hold exclusive|shared FILE WHAT
#       take it in the calling shell, for the rest of that shell's life
#
# The lock is a descriptor, so everything started under it inherits it and
# the lock lasts until the last of them exits: a make killed outright still
# holds it through the compilers, links and shards it left running. A process
# that already inherits a descriptor on FILE holds it through an ancestor, and
# passes straight through, so a sub-make never waits on its own parent; no
# target asks for a shared lock's exclusive upgrade in the same tree.
#
# The descriptor is the first free one of 5-9: the jobpool daemon closes those
# when it starts, so a daemon a build happens to start never keeps the lock.
#
# A wait tries without blocking first, then prints one timestamped line naming
# the last taker from FILE.owner (a note, never trusted for correctness),
# repeated every HELIX_BUILD_LOCK_REPEAT seconds (default 300).
# HELIX_BUILD_LOCK_TIMEOUT=<seconds> fails the wait after that long, and
# HELIX_BUILD_LOCK=0 turns the lock off. Without flock(1), or with a FILE this
# user cannot open, one warning, and no lock.

# build_lock_say MESSAGE: one timestamped line on stderr.
build_lock_say() { echo "[$(date +%H:%M:%S)] make: $*" >&2; }

# build_lock_skip REASON: warn once per process tree, then run unlocked.
build_lock_skip() {
    [ -n "${HELIX_BUILD_LOCK_WARNED:-}" ] || build_lock_say "$1: building without the build lock"
    export HELIX_BUILD_LOCK_WARNED=1
    return 0
}

build_lock_hold() {
    local mode=$1 file=$2 what=$3 flag=-x kind=exclusive fd ino limit repeat note waited="" step
    [ "${HELIX_BUILD_LOCK:-1}" != 0 ] || return 0
    command -v flock >/dev/null 2>&1 || {
        build_lock_skip "no flock(1) on PATH"
        return 0
    }
    { : >>"$file"; } 2>/dev/null || {
        build_lock_skip "cannot open $file"
        return 0
    }
    if [ -d "/proc/$BASHPID/fd" ]; then
        ino=$(stat -L -c %d:%i "$file" 2>/dev/null)
        stat -L -c %d:%i "/proc/$BASHPID/fd/"* 2>/dev/null | grep -qx "$ino" && return 0
    fi
    fd=""
    for ino in 5 6 7 8 9; do
        if [ ! -e "/proc/$BASHPID/fd/$ino" ]; then
            fd=$ino
            break
        fi
    done
    if [ -n "$fd" ]; then
        eval "exec $fd>>\"\$file\"" 2>/dev/null || fd=""
    else
        exec {fd}>>"$file" 2>/dev/null || fd=""
    fi
    [ -n "$fd" ] || {
        build_lock_skip "cannot open $file"
        return 0
    }
    if [ "$mode" = shared ]; then flag=-s kind=shared; fi
    if ! flock -n "$flag" "$fd"; then
        limit=${HELIX_BUILD_LOCK_TIMEOUT:-0}
        repeat=${HELIX_BUILD_LOCK_REPEAT:-300}
        while :; do
            note=$(head -n 1 "$file.owner" 2>/dev/null)
            build_lock_say "$what waits for the $kind lock ${file##*/}${note:+ (last taken: $note)}${waited:+, ${waited}s so far}; HELIX_BUILD_LOCK=0 skips it"
            step=$repeat
            if [ "$limit" -gt 0 ] && [ $((limit - ${waited:-0})) -lt "$step" ]; then step=$((limit - ${waited:-0})); fi
            flock -w "$step" "$flag" "$fd" && break
            waited=$((${waited:-0} + step))
            if [ "$limit" -gt 0 ] && [ "$waited" -ge "$limit" ]; then
                build_lock_say "$what gave up after ${limit}s waiting for ${file##*/} (HELIX_BUILD_LOCK_TIMEOUT)"
                eval "exec $fd>&-"
                return 1
            fi
        done
    fi
    printf '%s %s pid %s, since %s\n' "$kind" "$what" "$$" "$(date +%H:%M:%S)" >"$file.owner" 2>/dev/null
    return 0
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
    if [ "${1:-}" != exec ] || [ $# -lt 6 ] || [ "$5" != -- ]; then
        echo "usage: build-lock.sh exec exclusive|shared FILE WHAT -- CMD..." >&2
        exit 2
    fi
    build_lock_hold "$2" "$3" "$4" || exit 1
    shift 5
    exec "$@"
fi
