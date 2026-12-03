#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The lab farm, unattended (#1910): run nightly on helix-dev (the dev container on zeus) by a
# TrueNAS cron job. One run takes main's newest commit, builds the payloads its devices need,
# runs lab-farm.sh from a frozen copy of that commit, keeps every verdict, and posts one
# comment on #1910 when a device FAILs or its restore did not verify.
#
#   lab-farm-nightly.sh           one run
#
# A run:
#   1. In LAB_NIGHTLY_REPO (default ~/helix-lab-farm/repo, cloned from LAB_NIGHTLY_ORIGIN when
#      missing), fetch origin and check out origin/main detached, submodules updated.
#   2. For each platform the devices need, in turn: make <platform>-docker, then
#      make lab-payload LAB_PLATFORM=<platform> (ad5m and cc1 share build/armv7, so each
#      payload is made right after its own build).
#   3. git archive <commit> scripts config moonraker-plugin into the run's directory, and run
#      that copy of lab-farm.sh for LAB_NIGHTLY_DEVICES (default k1c,ad5m,ad5x,c5pro,cc1)
#      from the clone, its claims taken on thelio through scripts/lab-farm/claim-via-gate.sh.
#   4. Each device's record goes to results.jsonl (lab-farm.sh's LAB_RESULTS). For every
#      FAIL, RESTORE-FAILED or RESTORE-PENDING, one comment on #1910 through the gate names
#      the device, verdict, reason, first failing step and commit, and where the artifacts
#      are; addresses and user@host are scrubbed from it first. A failed fetch or build is
#      recorded and reported once, and its devices are not run.
#
# Settings come from LAB_NIGHTLY_ENV (default ~/.config/helix-lab-farm/env), sourced, and
# refused unless only its owner can read it: the device password variables the rows name,
# LAB_NIGHTLY_GATE (the gate's ssh destination; required) and LAB_NIGHTLY_GATE_KEY
# (default ~/.ssh/helix-lab-gate).
#
# State lives in LAB_NIGHTLY_DIR (default ${XDG_STATE_HOME:-~/.local/state}/helix-lab-farm):
#   results.jsonl          one record per device per run, only ever appended
#   runs/<stamp>/          run.log, build logs, the frozen runner and lab-farm's results (out/)
#                          for the newest LAB_NIGHTLY_KEEP_RUNS (30) runs
#   lock                   held for the whole run
#   quarantine/<device>    lab-farm.sh's (its LAB_STATE is this directory): a device whose
#                          restore did not verify is refused until the file is deleted
#
# Exit: lab-farm.sh's own (0 pass, 1 a walk failed, 2 not a pass, 3 all skipped, 5 a restore
# failed or is pending), 2 when the env file is missing, unsafe or names no gate, 3 when
# another run holds the lock, 4 when the fetch or every build failed.
#
# Test hooks: LAB_NIGHTLY_MAKE, LAB_NIGHTLY_GIT (the make and git to run).

set -uo pipefail

DIR="${LAB_NIGHTLY_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}/helix-lab-farm}"
REPO="${LAB_NIGHTLY_REPO:-$HOME/helix-lab-farm/repo}"
ORIGIN="${LAB_NIGHTLY_ORIGIN:-https://github.com/prestonbrown/helixscreen.git}"
DEVICES="${LAB_NIGHTLY_DEVICES:-k1c,ad5m,ad5x,c5pro,cc1}"
ENVF="${LAB_NIGHTLY_ENV:-$HOME/.config/helix-lab-farm/env}"
KEEP="${LAB_NIGHTLY_KEEP_RUNS:-30}"
MAKE="${LAB_NIGHTLY_MAKE:-make}"
GIT="${LAB_NIGHTLY_GIT:-git}"
RESULTS="$DIR/results.jsonl"

ln_ts() { date -u +%Y-%m-%dT%H:%M:%SZ; }
ln_log() { echo "[$(date -u +%H:%M:%S)] lab-farm-nightly: $*"; }

# Text fit for a public comment: no IPv4 or bracketed IPv6 address, no user@host, no home
# directory.
ln_scrub() {
    sed -E 's#[A-Za-z0-9._-]+@[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)*#<host>#g
            s#(^|[^0-9])[0-9]{1,3}(\.[0-9]{1,3}){3}([^0-9]|$)#\1<address>\3#g
            s#\[[0-9A-Fa-f:]*:[0-9A-Fa-f:]*\]#<address>#g
            s#/home/[^/ ]+#~#g; s#/root/#~/#g'
}

# One comment on #1910 through the gate: the body on stdin, scrubbed.
ln_report() {
    ln_scrub | ssh -i "${LAB_NIGHTLY_GATE_KEY:-$HOME/.ssh/helix-lab-gate}" -o BatchMode=yes \
        -o ConnectTimeout=15 -o IdentitiesOnly=yes "$LAB_NIGHTLY_GATE" report-1910 ||
        ln_log "the report to #1910 was not posted"
}

ln_record() { # <device> <verdict> <reason> [commit]
    jq -cn --arg ts "$(ln_ts)" --arg device "$1" --arg verdict "$2" --arg reason "$3" \
        --arg commit "${4:-}" '{ts: $ts, device: $device, verdict: $verdict, reason: $reason,
        version: "", commit: $commit, rss_kb: null, build: "dev-feature"}' >>"$RESULTS"
}

# The run is one compound command, read whole before it starts: the checkout below rewrites
# this very file when it runs from the clone, and bash reads a script as it goes.
{
    command -v jq >/dev/null || { echo "jq is required" >&2; exit 2; }
    [ $# -eq 0 ] || { sed -n '9,9p' "${BASH_SOURCE[0]}" | sed 's/^# //' >&2; exit 2; }

    mkdir -p "$DIR/runs" || exit 2
    exec 9>"$DIR/lock"
    if ! flock -n 9; then
        echo "another lab-farm nightly run holds $DIR/lock" >&2
        exit 3
    fi

    if [ ! -f "$ENVF" ]; then
        echo "lab-farm-nightly: no env file at $ENVF" >&2; exit 2
    fi
    mode=$(stat -c %a "$ENVF")
    if [ "${mode: -2}" != 00 ]; then
        echo "lab-farm-nightly: $ENVF is readable by others (mode $mode); chmod 600 it" >&2; exit 2
    fi
    set -a
    # shellcheck disable=SC1090  # the operator's own settings
    . "$ENVF"
    set +a
    [ -n "${LAB_NIGHTLY_GATE:-}" ] || { echo "lab-farm-nightly: $ENVF sets no LAB_NIGHTLY_GATE" >&2; exit 2; }

    stamp=$(date -u +%Y%m%dT%H%M%SZ)
    RUN="$DIR/runs/$stamp"
    mkdir -p "$RUN"
    exec >>"$RUN/run.log" 2>&1
    # Where the artifacts are, as a public comment may name it.
    tilde='~'
    where="helix-dev:${RUN/#$HOME/$tilde}"

    ln_log "run $stamp, devices $DEVICES"
    if [ ! -d "$REPO/.git" ]; then
        ln_log "cloning into $REPO"
        "$GIT" clone "$ORIGIN" "$REPO" 9>&- || {
            ln_record - BUILD-FAILED "clone failed"
            printf 'Lab farm nightly %s: the clone failed, no device ran.\n\nLog: %s/run.log\n' \
                "$stamp" "$where" | ln_report
            exit 4
        }
    fi
    if ! { "$GIT" -C "$REPO" fetch origin && "$GIT" -C "$REPO" checkout -q --detach origin/main &&
           "$GIT" -C "$REPO" submodule update --init --recursive; } 9>&-; then
        ln_record - BUILD-FAILED "fetch or checkout of origin/main failed"
        printf 'Lab farm nightly %s: the fetch or checkout of origin/main failed, no device ran.\n\nLog: %s/run.log\n' \
            "$stamp" "$where" | ln_report
        exit 4
    fi
    sha=$("$GIT" -C "$REPO" rev-parse HEAD)
    ln_log "commit $sha"

    # The platform each device needs, from the commit's own device rows.
    declare -A plat_of=()
    ok_devices=()
    IFS=, read -r -a want <<<"$DEVICES"
    for d in "${want[@]}"; do
        p=$(jq -r --arg n "$d" '.devices[] | select(.name == $n) | .lab.platform // empty' \
            "$REPO/config/perf_budgets.json" 2>/dev/null)
        [ -n "$p" ] && plat_of[$d]=$p || ln_log "no lab row for $d"
    done

    failed=()
    # In the order the devices were named.
    for p in $(for d in "${want[@]}"; do [ -n "${plat_of[$d]:-}" ] && echo "${plat_of[$d]}"; done | awk '!seen[$0]++'); do
        ln_log "building $p"
        # The lock stays with this script: a build's leftover child must not hold it into tomorrow.
        if "$MAKE" -C "$REPO" "$p-docker" >"$RUN/build-$p.log" 2>&1 9>&- &&
           "$MAKE" -C "$REPO" lab-payload "LAB_PLATFORM=$p" >>"$RUN/build-$p.log" 2>&1 9>&-; then
            for d in "${!plat_of[@]}"; do [ "${plat_of[$d]}" = "$p" ] && ok_devices+=("$d"); done
        else
            failed+=("$p")
            for d in "${!plat_of[@]}"; do
                [ "${plat_of[$d]}" = "$p" ] && ln_record "$d" BUILD-FAILED "the $p payload did not build" "$sha"
            done
        fi
    done
    if [ "${#failed[@]}" -gt 0 ]; then
        {
            printf 'Lab farm nightly %s: the payload build failed for %s at %s; their devices did not run.\n\n' \
                "$stamp" "${failed[*]}" "$sha"
            for p in "${failed[@]}"; do
                printf 'Last lines of build-%s.log:\n```\n' "$p"; tail -n 15 "$RUN/build-$p.log"; printf '```\n'
            done
            printf '\nLogs: %s/\n' "$where"
        } | ln_report
    fi
    [ "${#ok_devices[@]}" -gt 0 ] || { ln_log "nothing to run"; exit 4; }

    # The runner as of the commit, untouched by whatever the clone does next.
    mkdir -p "$RUN/runner"
    "$GIT" -C "$REPO" archive "$sha" scripts config moonraker-plugin | tar -x -C "$RUN/runner" || {
        ln_record - BUILD-FAILED "git archive of the runner failed" "$sha"; exit 4
    }
    devlist=$(printf '%s\n' "${ok_devices[@]}" | sort | paste -sd, -)
    ln_log "lab-farm for $devlist"
    ( cd "$REPO" && LAB_RESULTS="$RESULTS" LAB_STATE="$DIR" \
        HELIX_CLAIM="$RUN/runner/scripts/lab-farm/claim-via-gate.sh" \
        "$RUN/runner/scripts/lab-farm.sh" --devices "$devlist" --out "$RUN/out" \
        --payload-dir "$REPO/build/lab" "$sha" ) 9>&-
    rc=$?
    ln_log "lab-farm exit $rc"

    # One comment for every device that failed or whose restore did not verify.
    bad=$(awk -F'\t' '$3 == "FAIL" || $3 ~ /^RESTORE-/' "$RUN/out/verdicts.tsv" 2>/dev/null)
    if [ -n "$bad" ]; then
        {
            printf 'Lab farm nightly %s at %s:\n\n' "$stamp" "$sha"
            while IFS=$'\t' read -r _ts dev verdict reason version _commit _rss _build; do
                step=$(awk -F'\t' '$2 == "FAIL" { print $1 ": " $3; exit }' "$RUN/out/$dev/walk/summary.tsv" 2>/dev/null)
                printf -- '- **%s** %s: %s\n  installed %s; first failing step: %s\n  artifacts: %s/out/%s/\n' \
                    "$dev" "$verdict" "$reason" "${version:-unknown}" "${step:-none recorded}" "$where" "$dev"
            done <<<"$bad"
        } | ln_report
    fi

    # Run directories are named by UTC stamp, so name order is age order.
    mapfile -t runs < <(find "$DIR/runs" -mindepth 1 -maxdepth 1 -type d | sort)
    for (( k = 0; k < ${#runs[@]} - KEEP; k++ )); do rm -rf -- "${runs[$k]}"; done

    ln_log "done, exit $rc"
    exit "$rc"
}
