#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The lab farm, unattended (#1910): run nightly on helix-dev (the dev container on zeus) by a
# TrueNAS cron job. One run takes main's newest commit, builds the payloads its devices need,
# runs lab-farm.sh from a frozen copy of that commit, keeps every verdict, and posts one
# comment on #1910 when a device FAILs, is over a CPU or memory budget, or its restore did not
# verify.
#
#   lab-farm-nightly.sh                       one run
#   lab-farm-nightly.sh --trend [DEVICE] [N]  the last N measurements of each device (10)
#
# A run:
#   1. In LAB_NIGHTLY_REPO (default ~/helix-lab-farm/repo, cloned from LAB_NIGHTLY_ORIGIN when
#      missing), fetch origin and check out origin/main detached, submodules updated.
#   2. For each platform the devices need, in turn: make <platform>-docker with the mock
#      printer in the build (ENABLE_MOCKS=yes, which the print measurement drives), then
#      make lab-payload LAB_PLATFORM=<platform> (ad5m and cc1 share build/armv7, so each
#      payload is made right after its own build).
#   3. git archive <commit> scripts config moonraker-plugin into the run's directory, and run
#      that copy of lab-farm.sh for LAB_NIGHTLY_DEVICES (default k1c,ad5m,ad5x,c5pro,cc1)
#      with --perf from the clone, its claims taken on thelio through
#      scripts/lab-farm/claim-via-gate.sh.
#   4. Each device's record goes to results.jsonl (lab-farm.sh's LAB_RESULTS). For every
#      FAIL, RESTORE-FAILED or RESTORE-PENDING, the night's one comment on #1910 through the
#      gate names the device, verdict, reason, first failing step and commit, and where the
#      artifacts are; a NOT-A-PASS gets a line, as does each CPU or memory metric over budget
#      (with the commits since it was last inside) or unmeasured, and so does a night where no device ran (all
#      skipped, or nothing to run), so a broken gate, PATH or key cannot look like a quiet
#      night. Accounts, addresses, .local names, home paths and credential shapes are scrubbed
#      first; a body the gate still refuses is replaced by a fixed one. A missing docker, a
#      failed fetch or a failed build is recorded and reported once, and its devices do not run.
#
# Settings come from LAB_NIGHTLY_ENV (default ~/.config/helix-lab-farm/env), sourced, and
# refused unless it is this user's and nobody else can read it: the device password
# variables the rows name, LAB_NIGHTLY_GATE (the gate's ssh destination; required),
# LAB_NIGHTLY_GATE_KEY (default ~/.ssh/helix-lab-gate) and LAB_NIGHTLY_GATE_KNOWN_HOSTS (a
# file holding the gate's host key; default ~/.ssh/known_hosts). A run whose gate host key
# is not known stops before anything else (exit 2). ~/bin and ~/.local/bin go first on PATH.
#
# State lives in LAB_NIGHTLY_DIR (default ${XDG_STATE_HOME:-~/.local/state}/helix-lab-farm):
#   results.jsonl          one walk record and one "perf" record per device per run, only ever
#                          appended; --trend reads the latter
#   runs/<stamp>/          run.log, build logs, the frozen runner and lab-farm's results (out/)
#                          for the newest LAB_NIGHTLY_KEEP_RUNS (30) runs
#   lock                   held for the whole run
#   quarantine/<device>    lab-farm.sh's (its LAB_STATE is this directory): a device whose
#                          restore did not verify is refused until the file is deleted
#
# Exit: lab-farm.sh's own (0 pass, 1 a walk failed, 2 not a pass, 3 all skipped, 5 a restore
# failed or is pending), 2 when the env file is missing, unsafe or names no gate or the gate's
# host key is unknown, 3 when another run holds the lock, 4 when docker, the fetch or every
# build failed.
#
# Test hooks: LAB_NIGHTLY_MAKE, LAB_NIGHTLY_GIT, LAB_NIGHTLY_DOCKER (the make, git and docker
# to run).

set -uo pipefail

# Cron starts this through docker exec, whose PATH is the image's: the user's own tools
# (sshpass for the password rows) live in ~/bin and ~/.local/bin.
export PATH="$HOME/bin:$HOME/.local/bin:$PATH"

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DIR="${LAB_NIGHTLY_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}/helix-lab-farm}"
REPO="${LAB_NIGHTLY_REPO:-$HOME/helix-lab-farm/repo}"
ORIGIN="${LAB_NIGHTLY_ORIGIN:-https://github.com/prestonbrown/helixscreen.git}"
DEVICES="${LAB_NIGHTLY_DEVICES:-k1c,ad5m,ad5x,c5pro,cc1}"
ENVF="${LAB_NIGHTLY_ENV:-$HOME/.config/helix-lab-farm/env}"
KEEP="${LAB_NIGHTLY_KEEP_RUNS:-30}"
MAKE="${LAB_NIGHTLY_MAKE:-make}"
GIT="${LAB_NIGHTLY_GIT:-git}"
DOCKER="${LAB_NIGHTLY_DOCKER:-docker}"
RESULTS="$DIR/results.jsonl"

. "$HERE/lab-farm/gate-ssh.sh"

ln_ts() { date -u +%Y-%m-%dT%H:%M:%SZ; }
ln_log() { echo "[$(date -u +%H:%M:%S)] lab-farm-nightly: $*"; }

# Text fit for a public comment, and for the gate, which refuses the rest: no account or @,
# no IPv4 or IPv6 address, no .local name, no home directory, no credential shape.
ln_scrub() {
    sed -E 's#[A-Za-z0-9._-]+@[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)*#<host>#g; s#@# at #g
            :ip
            s#(^|[^0-9])[0-9]{1,3}(\.[0-9]{1,3}){3}(\.?([^0-9.]|$))#\1<address>\3#
            t ip
            s#\[[0-9A-Fa-f:]*:[0-9A-Fa-f:]*\]#<address>#g
            s#[0-9A-Fa-f]*::[0-9A-Fa-f:]*#<address>#g
            s#([0-9A-Fa-f]*:)*[0-9A-Fa-f]*[A-Fa-f][0-9A-Fa-f]*(:[0-9A-Fa-f]*){2,}#<address>#g
            s#[0-9A-Fa-f]+(:[0-9A-Fa-f]*){4,}#<address>#g
            s#/home/[^/ ]+#~#g; s#/root\b#~#g
            s#[A-Za-z0-9_~./-]*\.local\b[A-Za-z0-9_./-]*#<local>#g
            s#(gh[pousr]_|github_pat_)[A-Za-z0-9_]*#<token>#g
            s#[0-9A-Fa-f]{32,}#<hex>#g; s#[A-Za-z0-9+=]{40,}#<blob>#g'
}

# One comment on #1910 through the gate: the body on stdin, scrubbed. A body the gate still
# refuses (exit 126) is replaced by a fixed one, so a refusal never hides the night.
ln_report() {
    local body rc
    body=$(ln_scrub)
    printf '%s\n' "$body" | lab_gate_ssh report-1910; rc=$?
    if [ "$rc" = 126 ]; then
        ln_log "the gate refused the report; posting the fixed one"
        printf 'Lab farm nightly %s: a report was refused by the gate; see runs/%s/run.log in the nightly state directory on helix-dev.\n' \
            "$stamp" "$stamp" | lab_gate_ssh report-1910 || ln_log "the fixed report was not posted either"
    elif [ "$rc" != 0 ]; then
        ln_log "the report to #1910 was not posted (ssh exit $rc)"
    fi
}

ln_record() { # <device> <verdict> <reason> [commit]
    jq -cn --arg ts "$(ln_ts)" --arg device "$1" --arg verdict "$2" --arg reason "$3" \
        --arg commit "${4:-}" '{ts: $ts, device: $device, verdict: $verdict, reason: $reason,
        version: "", commit: $commit, rss_kb: null, build: "dev-feature"}' >>"$RESULTS"
}

# The last <n> measurements of each device: CPU in percent of one core, memory in MB as
# resident/peak.
ln_trend() { # [device] [n]
    local device="${1:-}" n="${2:-10}"
    [ -s "$RESULTS" ] || { echo "no results yet in $RESULTS" >&2; return 2; }
    [[ "$n" =~ ^[1-9][0-9]*$ ]] || { echo "N must be a positive whole number, not '$n'" >&2; return 2; }
    {
        printf 'time\tdevice\tverdict\tidle\tprint\tprint-off\tmem-start\tmem-tour\tmem-print\tcommit\n'
        jq -Rc 'fromjson? | objects' "$RESULTS" | jq -rs --arg device "$device" --argjson n "$n" '
            def v($m): [.metrics[] | select(.name == $m) | .value][0];
            def cpu($m): v($m) // "-" | tostring;
            def mb: if . == null then "-" else (. / 102.4 | round / 10 | tostring) end;
            def mem($p): "\(v("rss_" + $p) | mb)/\(v("peak_" + $p) | mb)";
            map(select(.kind == "perf" and ($device == "" or .device == $device)))
            | group_by(.device)[] | .[-$n:][]
            | [.ts, .device, .verdict, cpu("cpu_idle"), cpu("cpu_print"), cpu("cpu_print_anim_off"),
               mem("start"), mem("tour"), mem("print"), .commit[0:12]]
            | @tsv'
    } | column -t -s $'\t'
}

# What a device has not said, one line each: no measurement for another 7 nights (offline,
# claimed, quarantined, busy), and, the night of its fifth measurement, that no memory budget
# is set. A night is a walk record; a measured night writes its "perf" record first.
ln_gaps() { # <device> <this run's start>
    jq -Rc 'fromjson? | objects' "$RESULTS" | jq -rs --arg d "$1" --arg since "$2" '
        def measured: .kind == "perf" and any(.metrics[]?; .value != null);
        map(select(.device == $d)) as $r
        | [$r[] | select(measured)] as $m
        | (reduce $r[] as $x ({n: 0, fresh: false};
              if ($x | measured) then {n: 0, fresh: true}
              elif $x.kind == "perf" then .
              elif .fresh then .fresh = false
              else .n += 1 end) | .n) as $quiet
        | (if $quiet > 0 and $quiet % 7 == 0
           then "- **\($d)** no CPU or memory measurement for \($quiet) nights" else empty end),
          (if ($m | length) == 5 and $m[-1].ts >= $since
              and (any($m[-1].metrics[]; (.name | test("^(rss|peak)_")) and .budget != null) | not)
           then "- **\($d)** five measured nights and no memory budget: set mem_budget_kb (docs/devel/PERFORMANCE.md)"
           else empty end)'
}

# A night that ends before any device ran: one record, one report.
ln_stop() { # <reason>
    ln_record - BUILD-FAILED "$1" "${sha:-}"
    printf 'Lab farm nightly %s: %s; no device ran. Log: runs/%s/run.log in the nightly state directory on helix-dev.\n' \
        "$stamp" "$1" "$stamp" | ln_report
    exit 4
}

# The run is one compound command, read whole before it starts: the checkout below rewrites
# this very file when it runs from the clone, and bash reads a script as it goes.
{
    command -v jq >/dev/null || { echo "jq is required" >&2; exit 2; }
    [ "${1:-}" != --trend ] || { shift; ln_trend "$@"; exit; }
    [ $# -eq 0 ] || { sed -n '10,11p' "${BASH_SOURCE[0]}" | sed 's/^# //' >&2; exit 2; }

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
    if [ "${mode: -2}" != 00 ] || [ "$(stat -c %u "$ENVF")" != "$(id -u)" ]; then
        echo "lab-farm-nightly: $ENVF must be this user's own and readable by no one else (mode $mode); chown it and chmod 600 it" >&2
        exit 2
    fi
    set -a
    # shellcheck disable=SC1090  # the operator's own settings
    . "$ENVF"
    set +a
    [ -n "${LAB_NIGHTLY_GATE:-}" ] || { echo "lab-farm-nightly: $ENVF sets no LAB_NIGHTLY_GATE" >&2; exit 2; }
    if ! lab_gate_host_known; then
        echo "lab-farm-nightly: the gate's host key is not known; seed it with ssh-keyscan into" \
            "${LAB_NIGHTLY_GATE_KNOWN_HOSTS:-~/.ssh/known_hosts} (SCRIPTS_REFERENCE.md, lab farm nightly)" >&2
        exit 2
    fi

    stamp=$(date -u +%Y%m%dT%H%M%SZ)
    RUN="$DIR/runs/$stamp"
    mkdir -p "$RUN"
    exec >>"$RUN/run.log" 2>&1

    started=$(ln_ts)
    ln_log "run $stamp, devices $DEVICES"
    "$DOCKER" info >/dev/null 2>&1 9>&- || ln_stop "docker is not available inside helix-dev"
    if [ ! -d "$REPO/.git" ]; then
        ln_log "cloning into $REPO"
        "$GIT" clone "$ORIGIN" "$REPO" 9>&- || ln_stop "the clone failed"
    fi
    { "$GIT" -C "$REPO" fetch origin && "$GIT" -C "$REPO" checkout -f -q --detach origin/main &&
      "$GIT" -C "$REPO" submodule update --init --recursive --force; } 9>&- ||
        ln_stop "the fetch or checkout of origin/main failed"
    # The forced submodule update puts every patched file back to upstream, but the
    # record of the last apply survives it, so the drift check would read each
    # restored file as changed since the apply and refuse every build. reset-patches
    # also removes the files patches create and clears that record.
    "$MAKE" -C "$REPO" reset-patches 9>&- || ln_stop "resetting the submodule patches failed"
    sha=$("$GIT" -C "$REPO" rev-parse HEAD)
    short=${sha:0:12}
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
        if "$MAKE" -C "$REPO" "$p-docker" ENABLE_MOCKS=yes >"$RUN/build-$p.log" 2>&1 9>&- &&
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
        printf 'Lab farm nightly %s: the payload build failed for %s at %s; their devices did not run. Logs: %s in runs/%s/ in the nightly state directory on helix-dev.\n' \
            "$stamp" "${failed[*]}" "$short" "$(printf 'build-%s.log ' "${failed[@]}" | sed 's/ $//')" "$stamp" | ln_report
    fi
    [ "${#ok_devices[@]}" -gt 0 ] || { ln_log "nothing to run"; exit 4; }

    # The runner as of the commit, untouched by whatever the clone does next.
    mkdir -p "$RUN/runner"
    "$GIT" -C "$REPO" archive "$sha" scripts config moonraker-plugin | tar -x -C "$RUN/runner" ||
        ln_stop "the git archive of the runner failed"
    devlist=$(printf '%s\n' "${ok_devices[@]}" | sort | paste -sd, -)
    ln_log "lab-farm for $devlist"
    ( cd "$REPO" && LAB_RESULTS="$RESULTS" LAB_STATE="$DIR" \
        HELIX_CLAIM="$RUN/runner/scripts/lab-farm/claim-via-gate.sh" \
        "$RUN/runner/scripts/lab-farm.sh" --perf --devices "$devlist" --out "$RUN/out" \
        --payload-dir "$REPO/build/lab" "$sha" ) 9>&-
    rc=$?
    ln_log "lab-farm exit $rc"

    # One comment for the night when a device failed, its restore did not verify, it was not
    # a pass, a budget was broken or not measured, or nothing ran at all: a gate, PATH or key problem must not pass for a quiet night.
    v="$RUN/out/verdicts.tsv"
    bad=$(awk -F'\t' '$3 == "FAIL" || $3 ~ /^RESTORE-/' "$v" 2>/dev/null)
    notpass=$(awk -F'\t' '$3 == "NOT-A-PASS" { printf "- **%s** NOT-A-PASS: %s\n", $2, $4 }' "$v" 2>/dev/null)
    ran=$(awk -F'\t' '$3 == "PASS" || $3 == "FAIL" || $3 ~ /^RESTORE-/' "$v" 2>/dev/null)
    perf=$(cat "$RUN/out/perf.txt" 2>/dev/null
        for d in "${want[@]}"; do ln_gaps "$d" "$started"; done)
    if [ -n "$bad$notpass$perf" ] || [ -z "$ran" ]; then
        {
            printf 'Lab farm nightly %s at %s (lab-farm exit %s):\n\n' "$stamp" "$short" "$rc"
            while IFS=$'\t' read -r _ts dev verdict reason version _commit _rss _build; do
                [ -n "$dev" ] || continue
                step=$(awk -F'\t' '$2 == "FAIL" { print $1 ": " $3; exit }' "$RUN/out/$dev/walk/summary.tsv" 2>/dev/null)
                printf -- '- **%s** %s: %s\n  installed %s; first failing step: %s\n  artifacts: runs/%s/out/%s/ in the nightly state directory on helix-dev\n' \
                    "$dev" "$verdict" "$reason" "${version:-unknown}" "${step:-none recorded}" "$stamp" "$dev"
            done <<<"$bad"
            [ -z "$notpass" ] || printf '%s\n' "$notpass"
            [ -z "$perf" ] || printf '%s\n' "$perf"
            if [ -z "$ran" ]; then
                printf -- '- no device ran: %s\n' "$(awk -F'\t' '{ printf "%s%s %s: %s", sep, $2, $3, $4; sep = "; " }' "$v" 2>/dev/null)"
            fi
        } | ln_report
    fi

    # Run directories are named by UTC stamp, so name order is age order.
    mapfile -t runs < <(find "$DIR/runs" -mindepth 1 -maxdepth 1 -type d | sort)
    for (( k = 0; k < ${#runs[@]} - KEEP; k++ )); do rm -rf -- "${runs[$k]}"; done

    ln_log "done, exit $rc"
    exit "$rc"
}
