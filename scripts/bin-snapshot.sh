#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# bin-snapshot.sh take BINARY OWNER  print the path of a snapshot of BINARY for
#                                   process OWNER (the recipe shell) to run
# bin-snapshot.sh drop PATH          remove a snapshot `take` printed
# bin-snapshot.sh sweep DIR          remove the snapshots in DIR whose owner no
#                                   longer runs (make clean-tests)
#
# A run (a sweep's shards, a tag run, a suite report) runs one snapshot from
# start to end, so a relink in the middle of it never hands its later shards
# a different binary, and the relink never waits for it. The snapshot is a
# hard link beside BINARY, <dir>/.<name>.run-<pid namespace>_<OWNER>, which
# costs nothing: a link writes a new file and renames it into place
# (atomic-link), so the snapshot keeps the old inode whole. It stays in
# BINARY's directory because the binary finds its data root, its plugins and
# moonraker-plugin/ from its own path (/proc/self/exe), so a snapshot anywhere
# else would see another layout. Where a hard link fails it is a reflink copy,
# a full copy on a filesystem without reflinks, which says so. A link can race
# a relink renaming a new binary over BINARY, and fail for the moment the name
# is between files, so it is tried three times first. A second `take` for the
# same owner reuses its snapshot.
#
# Each owner also has a record, the empty directory <dir>/.runs/<ns>_<OWNER>,
# made before its snapshot and removed after it: a hard link shares the
# binary's times, so only the record says when the run began. Each `take`
# first sweeps: it removes the snapshots of owners in its own pid namespace
# that no longer run (a container that mounts the tree cannot see the host's
# processes, so it leaves theirs alone), of any record older than a day in
# every namespace (an owner killed outright, or one in a container since
# restarted), as no run lasts that long, and any snapshot whose record is gone.
#
# A missing BINARY prints BINARY itself, so the run fails as it would without
# a snapshot.

set -u

# forget DIR ID: remove owner ID's snapshots in DIR, then its record.
forget() {
    rm -f -- "$1"/.*.run-"$2"
    rm -rf -- "${1:?}/.runs/$2"
}

# sweep DIR: drop the snapshots of dead owners in this pid namespace, of every
# owner after a day, and those left without a record.
sweep() {
    local dir=$1 runs=$1/.runs ns d id f
    if [ -d "$runs" ]; then
        while IFS= read -r d; do
            forget "$dir" "${d##*/}"
        done < <(find "$runs" -mindepth 1 -maxdepth 1 -mmin +1440 2>/dev/null)
        ns=$(readlink /proc/self/ns/pid 2>/dev/null | tr -dc 0-9)
        ns=${ns:-0}
        for d in "$runs/${ns}_"*/; do
            [ -d "$d" ] || continue
            id=${d%/}
            id=${id##*/}
            case "${id#"${ns}_"}" in '' | *[!0-9]*) continue ;; esac
            [ -d "/proc/${id#"${ns}_"}" ] || kill -0 "${id#"${ns}_"}" 2>/dev/null || forget "$dir" "$id"
        done
    fi
    for f in "$dir"/.*.run-*_*; do
        [ -e "$f" ] || continue
        id=${f##*.run-}
        case "$id" in *[!0-9_]*) continue ;; esac
        [ -d "$runs/$id" ] || rm -f -- "$f"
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
        dir=$(dirname "$bin")
        sweep "$dir"
        ns=$(readlink /proc/self/ns/pid 2>/dev/null | tr -dc 0-9)
        id=${ns:-0}_$owner
        snap=$dir/.$(basename "$bin").run-$id
        mkdir -p "$dir/.runs/$id" 2>/dev/null || {
            echo "$bin"
            exit 0
        }
        if [ ! -f "$snap" ]; then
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
        id=${snap##*.run-}
        case "${snap##*/}" in
            .*.run-*_*) ;;
            *) exit 0 ;;
        esac
        case "$id" in '' | *[!0-9_]*) exit 0 ;; esac
        dir=$(dirname "$snap")
        rm -f -- "$snap"
        # The record goes once the owner has no snapshot left here.
        for f in "$dir"/.*.run-"$id"; do
            [ -e "$f" ] && exit 0
        done
        rm -rf -- "${dir:?}/.runs/$id"
        ;;
    sweep)
        sweep "${2:?usage: bin-snapshot.sh sweep DIR}"
        ;;
    *)
        echo "usage: bin-snapshot.sh take BINARY OWNER | drop PATH | sweep DIR" >&2
        exit 2
        ;;
esac
