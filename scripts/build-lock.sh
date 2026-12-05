#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The build lock: an exclusive flock(1) on a file beside the tree, one per
# object directory and one per binary (mk/build-lock.mk names them).
#
#   scripts/build-lock.sh exec FILE WHAT -- CMD...   take it, then exec CMD
#   scripts/build-lock.sh try FILE WHAT -- CMD...    the same, or exit 3 at once
#                                                    with a message when held
#   . scripts/build-lock.sh; build_lock_hold FILE WHAT
#                                                    take it in the calling
#                                                    shell, for its whole life
#
# The lock is a descriptor, so everything started under it inherits it and it
# lasts until the last of those exits: a make killed outright still holds it
# through the compilers and links it left running. A process that already
# inherits a descriptor on FILE holds the lock through an ancestor and passes
# straight through, so a sub-make never waits on its own parent. Python's
# subprocess closes inherited descriptors by default, so what a Python harness
# starts (xdist workers, the tests/ui app, mutate_diff's runs) never holds it.
#
# The descriptor is the first free one of 5-8: the jobpool daemon closes 3-9
# when it starts, and jobpool uses 9 for a lock of its own, so neither takes the
# build lock away or keeps it. Telling a free descriptor and an inherited lock
# apart needs /proc/<pid>/fd; without it (macOS, bash 3.2) the lock is skipped.
#
# A wait tries without blocking first, then prints one timestamped line naming
# the live holders (each process holding the lock, by pid and command),
# repeated every HELIX_BUILD_LOCK_REPEAT seconds (default 300).
# HELIX_BUILD_LOCK_TIMEOUT=<seconds> fails the wait after that long, and
# HELIX_BUILD_LOCK=0 turns the lock off. Without flock(1), /proc or a lock file
# this user can open: one warning, and no lock.

# build_lock_say MESSAGE: one timestamped line on stderr.
build_lock_say() { echo "[$(date +%H:%M:%S)] make: $*" >&2; }

# build_lock_skip REASON: warn once per process tree, then run unlocked.
build_lock_skip() {
    [ -n "${HELIX_BUILD_LOCK_WARNED:-}" ] || build_lock_say "$1: building without the build lock"
    export HELIX_BUILD_LOCK_WARNED=1
    return 0
}

# build_lock_holders FILE: "pid (command)" of the first processes holding
# FILE's lock (a descriptor on it whose fdinfo lists the lock; a waiter's has
# none), and how many more.
build_lock_holders() {
    local path link fd pid out="" n=0
    path=$(cd "${1%/*}" && pwd -P)/${1##*/}
    while IFS= read -r link; do
        pid=${link#/proc/}
        pid=${pid%%/*}
        fd=${link##*/}
        grep -q '^lock:' "/proc/$pid/fdinfo/$fd" 2>/dev/null || continue
        case " $out " in *" $pid ("*) continue ;; esac
        n=$((n + 1))
        [ "$n" -le 3 ] && out="$out${out:+, }$pid ($(cat "/proc/$pid/comm" 2>/dev/null || echo '?'))"
    done < <(find /proc/[0-9]*/fd -maxdepth 1 -lname "$path" 2>/dev/null)
    [ "$n" -le 3 ] || out="$out and $((n - 3)) more"
    echo "${out:-no process this user can see}"
}

# build_lock_hold FILE WHAT [try]: take FILE's lock for the calling shell.
# Returns 1 on a timeout, and 3 in try mode when another process holds it.
build_lock_hold() {
    local file=$1 what=$2 try=${3:-} fd="" n limit repeat waited=""
    [ "${HELIX_BUILD_LOCK:-1}" != 0 ] || return 0
    command -v flock >/dev/null 2>&1 || {
        build_lock_skip "no flock(1) on PATH"
        return 0
    }
    if [ -z "${BASHPID:-}" ] || [ ! -r "/proc/$BASHPID/fd" ]; then
        build_lock_skip "no /proc/<pid>/fd to keep the lock by"
        return 0
    fi
    { : >>"$file"; } 2>/dev/null || {
        build_lock_skip "cannot open $file"
        return 0
    }
    stat -L -c %d:%i "/proc/$BASHPID/fd/"* 2>/dev/null | grep -qx "$(stat -L -c %d:%i "$file")" && return 0
    for n in 5 6 7 8; do
        if [ ! -e "/proc/$BASHPID/fd/$n" ]; then
            fd=$n
            break
        fi
    done
    if [ -z "$fd" ] || ! eval "exec $fd>>\"\$file\"" 2>/dev/null; then
        build_lock_skip "no free descriptor in 5-8 for $file"
        return 0
    fi
    limit=${HELIX_BUILD_LOCK_TIMEOUT:-0}
    repeat=${HELIX_BUILD_LOCK_REPEAT:-300}
    case "$limit$repeat" in *[!0-9]*)
        build_lock_say "HELIX_BUILD_LOCK_TIMEOUT and HELIX_BUILD_LOCK_REPEAT take whole seconds"
        return 1 ;;
    esac
    [ "$repeat" -gt 0 ] || repeat=300
    if ! flock -n -x "$fd"; then
        if [ -n "$try" ]; then
            build_lock_say "another make is building in this tree: ${file##*/} is held by $(build_lock_holders "$file"); $what did not run"
            eval "exec $fd>&-"
            return 3
        fi
        while :; do
            build_lock_say "$what waits for ${file##*/}, held by $(build_lock_holders "$file")${waited:+, ${waited}s so far}; HELIX_BUILD_LOCK_TIMEOUT=<s> gives up, HELIX_BUILD_LOCK=0 skips it"
            n=$repeat
            if [ "$limit" -gt 0 ] && [ $((limit - ${waited:-0})) -lt "$n" ]; then n=$((limit - ${waited:-0})); fi
            flock -w "$n" -x "$fd" && break
            waited=$((${waited:-0} + n))
            if [ "$limit" -gt 0 ] && [ "$waited" -ge "$limit" ]; then
                build_lock_say "$what gave up after ${limit}s waiting for ${file##*/} (HELIX_BUILD_LOCK_TIMEOUT)"
                eval "exec $fd>&-"
                return 1
            fi
        done
    fi
    return 0
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
    case "${1:-}" in exec | try) ;; *) set -- ;; esac
    if [ $# -lt 5 ] || [ "$4" != -- ]; then
        echo "usage: build-lock.sh exec|try FILE WHAT -- CMD..." >&2
        exit 2
    fi
    mode=$1
    build_lock_hold "$2" "$3" "${mode#exec}"
    rc=$?
    [ "$rc" -eq 0 ] || exit "$rc"
    shift 4
    exec "$@"
fi
