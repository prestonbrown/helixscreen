#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# bin-snapshot.sh take BINARY OWNER  print the path of a snapshot of BINARY for
#                                   process OWNER (the recipe shell) to run
# bin-snapshot.sh drop PATH          remove a snapshot `take` printed
# bin-snapshot.sh sweep DIR          remove the snapshots under DIR/.runs whose
#                                   owner no longer runs (make clean-tests)
#
# A run (a sweep's shards, a tag run, a suite report) runs one snapshot from
# start to end, so a relink in the middle of it never hands its later shards
# a different binary, and the relink never waits for it. The snapshot is a
# hard link in <BINARY's dir>/.runs/<pid namespace>_<OWNER>/, which costs nothing: a
# link writes a new file and renames it into place (atomic-link), so the
# snapshot keeps the old inode whole. Where a hard link fails it is a reflink
# copy, a full copy on a filesystem without reflinks, which says so. A link can
# race a relink renaming a new binary over BINARY, and fail for the moment the
# name is between files, so it is tried three times first. A second `take` for
# the same owner reuses its snapshot. Each `take` first sweeps: it removes the
# snapshots of owners in its own pid namespace that no longer run (a container
# that mounts the tree cannot see the host's processes, so it leaves theirs
# alone), and any older than a day in every namespace (an owner killed outright,
# or one in a container since restarted), as no run lasts that long.
#
# A missing BINARY prints BINARY itself, so the run fails as it would without
# a snapshot.

set -u

# sweep RUNS: drop the snapshots of dead owners in this pid namespace, and of
# every owner after a day.
sweep() {
    local runs=$1 ns d p
    [ -d "$runs" ] || return 0
    find "$runs" -mindepth 1 -maxdepth 1 -mmin +1440 -exec rm -rf {} + 2>/dev/null
    ns=$(readlink /proc/self/ns/pid 2>/dev/null | tr -dc 0-9)
    ns=${ns:-0}
    for d in "$runs/${ns}_"*/; do
        [ -d "$d" ] || continue
        p=${d%/}
        p=${p##*/"${ns}_"}
        case "$p" in '' | *[!0-9]*) continue ;; esac
        [ -d "/proc/$p" ] || kill -0 "$p" 2>/dev/null || rm -rf -- "${runs:?}/${ns}_$p"
    done
}

case "${1:-}" in
    take)
        bin=${2:?usage: bin-snapshot.sh take BINARY OWNER}
        owner=${3:?usage: bin-snapshot.sh take BINARY OWNER}
        [ -f "$bin" ] || {
            echo "$bin"
            exit 0
        }
        runs=$(dirname "$bin")/.runs
        mkdir -p "$runs" 2>/dev/null || {
            echo "$bin"
            exit 0
        }
        sweep "$runs"
        ns=$(readlink /proc/self/ns/pid 2>/dev/null | tr -dc 0-9)
        snap=$runs/${ns:-0}_$owner/$(basename "$bin")
        if [ ! -f "$snap" ]; then
            mkdir -p "${snap%/*}" || {
                echo "$bin"
                exit 0
            }
            for _ in 1 2 3; do
                ln -f "$bin" "$snap" 2>/dev/null && break
                sleep 0.1
            done
            if [ ! -f "$snap" ]; then
                echo "[$(date +%H:%M:%S)] bin-snapshot: cannot hard-link $bin, copying it for this run" >&2
                cp --reflink=auto "$bin" "$snap" || {
                    echo "$bin"
                    exit 0
                }
            fi
        fi
        echo "$snap"
        ;;
    drop)
        snap=${2:?usage: bin-snapshot.sh drop PATH}
        dir=${snap%/*}
        case "${dir%/*}" in
            */.runs) rm -rf -- "$dir" ;;
        esac
        ;;
    sweep)
        sweep "${2:?usage: bin-snapshot.sh sweep DIR}/.runs"
        ;;
    *)
        echo "usage: bin-snapshot.sh take BINARY OWNER | drop PATH | sweep DIR" >&2
        exit 2
        ;;
esac
