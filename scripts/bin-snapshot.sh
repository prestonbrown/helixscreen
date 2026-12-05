#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# bin-snapshot.sh take BINARY OWNER  print the path of a snapshot of BINARY for
#                                   process OWNER (the recipe shell) to run
# bin-snapshot.sh drop PATH          remove a snapshot `take` printed
#
# A run (a sweep's shards, a tag run, a suite report) runs one snapshot from
# start to end, so a relink in the middle of it never hands its later shards
# a different binary, and the relink never waits for it. The snapshot is a
# hard link in <BINARY's dir>/.runs/<pid namespace>_<OWNER>/, which costs nothing: a
# link writes a new file and renames it into place (atomic-link), so the
# snapshot keeps the old inode whole. Where a hard link fails it is a reflink
# copy, a full copy on a filesystem without reflinks. A second `take` for the
# same owner reuses its snapshot. Each `take` first removes the snapshots of
# owners in its own pid namespace that no longer run (a container that mounts
# the tree cannot see the host's processes, so it leaves theirs alone), and
# make clean-tests removes them all.
#
# A missing BINARY prints BINARY itself, so the run fails as it would without
# a snapshot.

set -u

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
        ns=$(readlink /proc/self/ns/pid 2>/dev/null | tr -dc 0-9)
        ns=${ns:-0}
        for d in "$runs/${ns}_"*/; do
            [ -d "$d" ] || continue
            p=${d%/}
            p=${p##*/"${ns}_"}
            case "$p" in '' | *[!0-9]*) continue ;; esac
            [ -d "/proc/$p" ] || kill -0 "$p" 2>/dev/null || rm -rf -- "${runs:?}/${ns}_$p"
        done
        snap=$runs/${ns}_$owner/$(basename "$bin")
        if [ ! -f "$snap" ]; then
            if ! mkdir -p "${snap%/*}" ||
                ! { ln -f "$bin" "$snap" 2>/dev/null || cp --reflink=auto "$bin" "$snap"; }; then
                echo "$bin"
                exit 0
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
    *)
        echo "usage: bin-snapshot.sh take BINARY OWNER | drop PATH" >&2
        exit 2
        ;;
esac
