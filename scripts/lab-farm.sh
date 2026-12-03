#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Lab smoke farm runner (#1910): walk a dev-feature build of one commit with lab-smoke.sh on
# each lab printer, then leave every printer exactly as it was.
#
#   scripts/lab-farm.sh [--devices NAME,...] [--out DIR] [--payload-dir DIR] [--rss] [--dry-run] <commit>
#
# The build is STAGED, never deployed. Per printer: stage the payload in a sibling of the
# install (the row's lab.stage_dir), stop the service, run the staged launcher against copies
# of the live config files, walk it, kill it, start the service again. The install tree,
# settings.json and helixscreen.env are only ever read, and a manifest of the install (every
# file's checksum, every link and its target's checksum) taken before and after proves it.
# The staged copy carries no helix-watchdog and no platform/hooks.sh, so the launcher arms no
# rollback guard and runs no platform start hook. The verdict covers the dev-feature build of
# the commit, not the package or the install path.
#
# Devices are the rows of config/perf_budgets.json that carry a "lab" object:
#   platform           payload name: <payload-dir>/<platform>.tar (make lab-payload PLATFORM=...)
#   install_dir        the install, as the app sees it (inside chroot when there is one)
#   stage_dir          where the stage goes, same disk as the install, never RAM
#   moonraker          http://HOST:PORT; empty reads moonraker_host from the device's settings
#   chroot             overrides the row's chroot
#   service_stop/start override the row's commands
#   stop_via           row (default) | deploy-stop-app (scripts/deploy-stop-app-remote.sh,
#                      start = service_start) | moonraker-service (Moonraker's service API)
#   drm_hold           a DRM device held open from before the stop until the restored app has it
#   camera_forbidden   true: a camera widget on the home layout skips the device
#
# Every printer-side command is BusyBox sh. lab-smoke.sh runs here, on the runner host: its
# --bin is a wrapper that runs `helix-screen ctl` of the stage on the device over ssh, and its
# idle check asks the printer's Moonraker over the LAN.
#
# Never while printing: print_stats.state must read standby, complete, cancelled or error
# before the claim, right before the stop, before the walk, and before the restore; anything
# else, unreadable included, is busy. Busy before the stop skips the device untouched. Busy at
# restore time leaves the staged app (a working UI) for the print and polls every
# LAB_RESTORE_POLL seconds up to LAB_RESTORE_WAIT, then restores; past that bound it is
# RESTORE-PENDING.
#
# A dead-man timer runs on the device beside the staged app: unless the runner disarms or
# extends it within LAB_DEADMAN seconds, it kills the staged app and starts the service, so a
# dropped connection or a dead runner still brings the printer back.
#
# Results: <out>/<device>/ holds before/ and after/ (manifest, version, Moonraker database
# namespaces, plugin-state snapshot), walk/ (lab-smoke's summary.tsv and PNGs) and verdict.tsv:
#   <utc> <device> PASS|FAIL|NOT-A-PASS|SKIPPED|RESTORE-FAILED|RESTORE-PENDING <reason> <installed version> <commit> <rss_kb|-> dev-feature build
#
#   0  every device that ran passed, and at least one ran
#   1  a walk failed on at least one device
#   2  not a pass: bad arguments or payload, missing credentials, a stage or launch failure,
#      lab-smoke exit 2, 4 or 64
#   3  every selected device was skipped (offline, busy, claimed, quarantined, install
#      mismatch, camera)
#   5  a restore failed or is pending: a printer is not as it was. The device's claim is kept
#      and $LAB_STATE/quarantine/<device> refuses it until someone deletes the file
# Precedence 5, 1, 2, 0; 3 only when nothing ran.
#
# Environment: BUDGETS, LAB_SSH_OPTS (extra ssh options), each row's password_env, LAB_RESULTS
# (a JSONL file to append one record per device to), LAB_STATE (quarantine dir parent),
# LAB_RESTORE_WAIT (21600 s), LAB_RESTORE_POLL (60 s), LAB_DEADMAN (1800 s), SETTLE (30 s,
# --rss), LAB_PING_WAIT (60 s), LAB_START_WAIT (30 s for the restored app to appear),
# LAB_STABLE (20 s it must then stay up), LAB_DRM_WAIT (60 s for it to open the DRM device).
# Test hooks: LAB_DEVICE_ROOT reads that directory as the device's "/"; LAB_SMOKE,
# LAB_SNAPSHOT and HELIX_CLAIM name the walk, the snapshot tool and the claim tool.
#
# Run it from thelio's main checkout: helix-claim's claims live in that repository, where the
# sessions holding devices look.

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SELF="$HERE/$(basename "${BASH_SOURCE[0]}")"
export BUDGETS="${BUDGETS:-$HERE/../config/perf_budgets.json}"
LAB_SMOKE="${LAB_SMOKE:-$HERE/lab-smoke.sh}"
LAB_SNAPSHOT="${LAB_SNAPSHOT:-$HERE/plugin-state-snapshot.sh}"
HELIX_CLAIM="${HELIX_CLAIM:-$HERE/helix-claim}"
LAB_STATE="${LAB_STATE:-${XDG_STATE_HOME:-$HOME/.local/state}/helix-lab-farm}"
LAB_RESULTS="${LAB_RESULTS:-}"
LAB_RESTORE_WAIT="${LAB_RESTORE_WAIT:-21600}"
LAB_RESTORE_POLL="${LAB_RESTORE_POLL:-60}"
LAB_DEADMAN="${LAB_DEADMAN:-1800}"
LAB_DEADMAN_TICK="${LAB_DEADMAN_TICK:-5}"
LAB_PING_WAIT="${LAB_PING_WAIT:-60}"
LAB_STABLE="${LAB_STABLE:-20}"
LAB_START_WAIT="${LAB_START_WAIT:-30}"
LAB_DRM_WAIT="${LAB_DRM_WAIT:-60}"
SETTLE="${SETTLE:-30}"
export LAB_DEVICE_ROOT="${LAB_DEVICE_ROOT:-}"
export LAB_SSH_OPTS="${LAB_SSH_OPTS:-}"
LAB_SOCK=/tmp/helix-lab.sock
# Moonraker database namespaces the app writes.
LAB_DB_NAMESPACES="helix-screen lane_data mainsail fluidd"

# shellcheck source=lib/farm_devices.sh
. "$HERE/lib/farm_devices.sh"
# shellcheck source=lib/printer_side.sh
. "$HERE/lib/printer_side.sh"
# lab_config_moonraker, lab_in_list and LAB_IDLE_STATES: one definition of "idle".
# shellcheck source=lab-smoke.sh
. "$HERE/lab-smoke.sh"

lf_ts() { date -u +%Y-%m-%dT%H:%M:%SZ; }
lf_log() { echo "[$(date -u +%H:%M:%S)] lab-farm: $*" >&2; }
lf_usage() { sed -n '7p' "$SELF" | sed 's/^# \{0,1\}//' >&2; }

# The user config files and dirs the stage copies: the installer's own list.
lf_config_list() { # <variable name>
    sed -n "s/^$1=\"\(.*\)\"\$/\1/p" "$HERE/../config/restore-user-config.sh"
}

# --- the printer-side half ----------------------------------------------------------------
# One verb per ssh call, read from stdin by `sh -s -- <verb> <args>`. R is the device's "/"
# (empty on a device). A path "as the app sees it" is inside the chroot when there is one;
# HP prefixes it with R and the chroot to name it from the host.
read -r -d '' LAB_REMOTE <<'REMOTE_EOF'
set -u
HELIX_PROC_ROOT="$R/proc"
verb="$1"; shift

hp() { printf '%s%s%s' "$R" "$CHROOT" "$1"; }
# A path the app is given: chroot-relative under a chroot, else from the host (with R).
ap() { if [ -n "$CHROOT" ]; then printf '%s' "$1"; else printf '%s%s' "$R" "$1"; fi; }

# Is exe $1 the binary under dir $2 (as the app sees it)?
exe_in() {
    case "$1" in
        "$(hp "$2")"/bin/helix-screen*|"$2"/bin/helix-screen*) return 0 ;;
    esac
    return 1
}

# Pids of live helix-screen processes (never a ctl client) running from dir $1.
pids_in() {
    for d in "$HELIX_PROC_ROOT"/[0-9]*; do
        [ -r "$d/cmdline" ] || continue
        a0=$(tr '\000' '\n' < "$d/cmdline" 2>/dev/null | awk 'NR == 1 { print; exit }')
        case "$a0" in */helix-screen|helix-screen) ;; *) continue ;; esac
        a1=$(tr '\000' '\n' < "$d/cmdline" 2>/dev/null | awk 'NR == 2 { print; exit }')
        [ "$a1" = ctl ] && continue
        exe_in "$(app_exe "$d")" "$1" && echo "${d##*/}"
    done
}

# The real file behind a config path, following absolute links inside the root.
deref() {
    _p="$1"; _n=0
    while [ -L "$_p" ] && [ "$_n" -lt 8 ]; do
        _t=$(readlink "$_p")
        case "$_t" in /*) _p="$R$CHROOT$_t" ;; *) _p="${_p%/*}/$_t" ;; esac
        _n=$((_n + 1))
    done
    printf '%s' "$_p"
}

# Every entry under dir $1: D dir, F file + checksum, L link -> target, T link target checksum.
manifest() {
    _sum=$(pick_sum)
    ( cd "$1" 2>/dev/null || exit 0
      find . | sort | while IFS= read -r p; do
          if [ -L "$p" ]; then
              echo "L $p -> $(readlink "$p")"
              _r=$(deref "$p")
              [ -f "$_r" ] && echo "T $p $($_sum < "$_r" | awk '{ print $1 }')"
          elif [ -f "$p" ]; then echo "F $p $($_sum < "$p" | awk '{ print $1 }')"
          elif [ -d "$p" ]; then echo "D $p"
          fi
      done )
}

in_root() { # <path as the app sees it> [args]
    _c="$1"; shift
    if [ -n "$CHROOT" ]; then chroot "$R$CHROOT" "$_c" "$@"; else "$R$_c" "$@"; fi
}

kill_wait() { # <pids>
    [ -n "$*" ] || return 0
    kill "$@" 2>/dev/null
    _i=0
    while [ "$_i" -lt 10 ]; do
        _alive=""
        for _p in "$@"; do kill -0 "$_p" 2>/dev/null && _alive=1; done
        [ -z "$_alive" ] && return 0
        sleep 1; _i=$((_i + 1))
    done
    kill -9 "$@" 2>/dev/null
}

case "$verb" in
inventory) # <install>
    a=$(app_proc) || a=""
    [ -n "$a" ] || { echo "APP none"; exit 0; }
    echo "APP ${a##*/} $(app_exe "$a")"
    echo "VERSION $(in_root "$1/bin/helix-screen" --version 2>/dev/null | awk 'NR == 1')"
    manifest "$(hp "$1")" | sed 's/^/M /'
    ;;
config) # <install> <file>: one live config file, dereferenced
    _f=$(deref "$(hp "$1")/config/$2")
    [ -f "$_f" ] && cat "$_f"
    ;;
space) # <stage>: KB free on the stage's filesystem
    _d=$(hp "$1"); _d=${_d%/*}
    df -kP "${_d:-/}" 2>/dev/null | awk 'NR == 2 { print $4 }'
    ;;
prepare) # <stage> <install> <files> <dirs> [drm]
    HS=$(hp "$1"); HI=$(hp "$2")
    [ -x "$HS/bin/helix-screen" ] && [ -f "$HS/bin/helix-launcher.sh" ] || { echo "PREPARE no payload in $1"; exit 0; }
    rm -f "$HS/bin/helix-watchdog"; rm -rf "$HS/platform"
    mkdir -p "$HS/config" "$HS/shots" "$HS/cache" || { echo "PREPARE cannot write $1"; exit 0; }
    for f in $3; do
        _s=$(deref "$HI/config/$f")
        [ -f "$_s" ] && { cat "$_s" > "$HS/config/$f" || { echo "PREPARE cannot copy $f"; exit 0; }; }
    done
    for d in $4; do
        _s=$(deref "$HI/config/$d")
        [ -d "$_s" ] && { mkdir -p "$HS/config/$d" && cp -R "$_s/." "$HS/config/$d/"; }
    done
    _env="$HS/config/helixscreen.env"
    [ -f "$_env" ] || : > "$_env"
    grep -v -e '^HELIX_REMOTE_CONTROL=' -e '^HELIX_REMOTE_SOCKET=' -e '^HELIX_DISABLE_AUTO_UPDATES=' \
        "$_env" > "$_env.new"
    { echo "HELIX_REMOTE_CONTROL=1"; echo "HELIX_REMOTE_SOCKET=$SOCK"
      echo "HELIX_DISABLE_AUTO_UPDATES=1"; } >> "$_env.new"
    mv "$_env.new" "$_env" && echo "PREPARE ok"
    ;;
drmhold) # <device> <seconds>: hold the device open until released or the bound passes
    _flag="$R/tmp/helix-lab.drmhold"
    : > "$_flag"
    ( exec 3>"$R$1"; _i=0
      while [ -e "$_flag" ] && [ "$_i" -lt "$2" ]; do sleep 1; _i=$((_i + 1)); done
    ) >/dev/null 2>&1 </dev/null &
    echo "DRMHOLD $!"
    ;;
drmrelease) # <device> <install> <wait> <holder pid>: release once the restored app has it
    _i=0; _held=""
    while [ "$_i" -lt "$3" ]; do
        for p in $(pids_in "$2"); do
            for _l in "$HELIX_PROC_ROOT/$p"/fd/*; do
                [ "$(readlink "$_l" 2>/dev/null)" = "$1" ] && _held=1
            done
        done
        [ -n "$_held" ] && break
        sleep 1; _i=$((_i + 1))
    done
    rm -f "$R/tmp/helix-lab.drmhold"; kill "$4" 2>/dev/null
    if [ -n "$_held" ]; then echo "DRM held-by-app"; else echo "DRM not-held"; fi
    ;;
stop) # <command>: stop the service and confirm no app is left
    sh -c "$1" >/dev/null 2>&1
    _i=0
    while [ "$_i" -lt 15 ]; do
        app_proc >/dev/null || { echo "STOPPED ok"; exit 0; }
        sleep 1; _i=$((_i + 1))
    done
    echo "STOPPED still-running"
    ;;
launch) # <stage> [drm]: start the staged launcher, report the staged app's pid
    _env="HELIX_CACHE_DIR=$1/cache HELIX_LOG_DEST=file HELIX_LOG_FILE=$1/lab.log HELIX_DISABLE_AUTO_UPDATES=1"
    [ -n "${2:-}" ] && _env="$_env HELIX_DRM_DEVICE=$2"
    _ss=""; command -v setsid >/dev/null 2>&1 && _ss=setsid
    if [ -n "$CHROOT" ]; then
        # shellcheck disable=SC2086
        $_ss chroot "$R$CHROOT" sh -c "cd $1 && exec env $_env ./bin/helix-launcher.sh" >/dev/null 2>&1 </dev/null &
    else
        # shellcheck disable=SC2086
        ( cd "$R$1" && exec $_ss env $_env ./bin/helix-launcher.sh ) >/dev/null 2>&1 </dev/null &
    fi
    echo "LAUNCHER $!"
    _i=0
    while [ "$_i" -lt 30 ]; do
        _p=$(pids_in "$1" | awk 'NR == 1')
        [ -n "$_p" ] && { echo "APP $_p"; exit 0; }
        sleep 1; _i=$((_i + 1))
    done
    echo "APP none"
    ;;
arm) # <stage> <seconds> <tick> <start command>: the dead-man timer
    _a="$(hp "$1")/.armed"
    echo $(( $(date +%s) + $2 )) > "$_a" || { echo "ARMED failed"; exit 0; }
    ( trap '' HUP
      while [ -e "$_a" ]; do
          _dl=$(cat "$_a" 2>/dev/null)
          if [ -n "$_dl" ] && [ "$(date +%s)" -ge "$_dl" ]; then
              rm -f "$_a"
              # shellcheck disable=SC2046  # one word per pid
              kill_wait $(pids_in "$1")
              sh -c "$4"
              rm -f "$R/tmp/helix-lab.drmhold"
              exit 0
          fi
          sleep "$3"
      done
    ) >/dev/null 2>&1 </dev/null &
    echo "ARMED $!"
    ;;
kick) # <stage> <seconds>: move the dead-man's deadline
    _a="$(hp "$1")/.armed"
    [ -e "$_a" ] && echo $(( $(date +%s) + $2 )) > "$_a"
    ;;
disarm) # <stage> <dead-man pid>
    rm -f "$(hp "$1")/.armed"; kill "$2" 2>/dev/null; echo "DISARMED"
    ;;
killstage) # <stage> <launcher pid>
    # shellcheck disable=SC2046  # one word per pid
    kill_wait $(pids_in "$1") ${2:-}
    if [ -n "$(pids_in "$1")" ]; then echo "KILLED still-running"; else echo "KILLED ok"; fi
    ;;
start) # <command> <install> <stable seconds> <wait seconds>: start the service; the app must stay up
    sh -c "$1" >/dev/null 2>&1
    _i=0; _p=""
    while [ "$_i" -lt "$4" ]; do
        _p=$(pids_in "$2" | awk 'NR == 1')
        [ -n "$_p" ] && break
        sleep 1; _i=$((_i + 1))
    done
    [ -n "$_p" ] || { echo "START none"; exit 0; }
    sleep "$3"
    if kill -0 "$_p" 2>/dev/null && [ -d "$HELIX_PROC_ROOT/$_p" ]; then echo "START $_p"; else echo "START died"; fi
    ;;
state) # <stage> <install>: what a failed restore left
    _s=$(pids_in "$2" | awk 'NR == 1'); _g=$(pids_in "$1" | awk 'NR == 1')
    _d=gone; [ -e "$(hp "$1")" ] && _d=present
    _sv=stopped; [ -n "$_s" ] && _sv="running (pid $_s)"
    echo "service $_sv; staged app ${_g:-gone}; stage dir $_d"
    ;;
rss) # <pid>
    awk '/^VmRSS:/ { print $2 }' "$HELIX_PROC_ROOT/$1/status" 2>/dev/null
    ;;
rmstage) # <stage>
    _h=$(hp "$1")
    rm -rf "$_h"
    if [ -e "$_h" ]; then echo "RMSTAGE failed"; else echo "RMSTAGE ok"; fi
    ;;
esac
REMOTE_EOF

# --- the runner ---------------------------------------------------------------------------

# Row fields; a lab field outranks the row's own.
lf_field() { jq -r ".devices[$1].$2 // \"\"" "$BUDGETS"; }
lf_lab() { jq -r ".devices[$1].lab.$2 // \"\"" "$BUDGETS"; }

# lf_load <row index>: the current device's globals.
lf_load() {
    D_NAME=$(lf_field "$1" name)
    D_HOST=$(lf_field "$1" ssh)
    D_PASS_ENV=$(lf_field "$1" password_env)
    D_CHROOT=$(lf_lab "$1" chroot); [ -n "$D_CHROOT" ] || D_CHROOT=$(lf_field "$1" chroot)
    D_STOP=$(lf_lab "$1" service_stop); [ -n "$D_STOP" ] || D_STOP=$(lf_field "$1" service_stop)
    D_START=$(lf_lab "$1" service_start); [ -n "$D_START" ] || D_START=$(lf_field "$1" service_start)
    D_STOP_VIA=$(lf_lab "$1" stop_via); [ -n "$D_STOP_VIA" ] || D_STOP_VIA=row
    D_PLATFORM=$(lf_lab "$1" platform)
    D_INSTALL=$(lf_lab "$1" install_dir)
    D_STAGE=$(lf_lab "$1" stage_dir)
    D_MR=$(lf_lab "$1" moonraker)
    D_DRM=$(lf_lab "$1" drm_hold)
    D_CAMERA_FORBIDDEN=$(jq -r ".devices[$1].lab.camera_forbidden // false" "$BUDGETS")
    farm_device_ssh "$BUDGETS" "$1"
}

# Run a command string on the device.
lf_ssh() { "${FARM_SSH[@]}" "${FARM_SSH_OPTS[@]}" "$D_HOST" "$@"; }

# lf_remote <verb> [args]: one printer-side verb; its stdout is the answer.
lf_remote() {
    local cmd="sh -s --" a
    for a in "$@"; do cmd+=" $(shquote "$a")"; done
    { printf 'R=%s\nCHROOT=%s\nSOCK=%s\n' "$(shquote "$LAB_DEVICE_ROOT")" "$(shquote "$D_CHROOT")" \
          "$(shquote "$LAB_SOCK")"
      cat "$HERE/lib/printer_side.sh"
      printf '%s\n' "$LAB_REMOTE"; } | lf_ssh "$cmd" 2>/dev/null
}

# A path the device's host shell names, and the one the app is given.
lf_hp() { printf '%s%s%s' "$LAB_DEVICE_ROOT" "$D_CHROOT" "$1"; }
lf_ap() { if [ -n "$D_CHROOT" ]; then printf '%s' "$1"; else printf '%s%s' "$LAB_DEVICE_ROOT" "$1"; fi; }

# The ctl client of the stage, run on the device: `lab-farm.sh --ctl-for <device> ctl ARGS`.
# lab-smoke.sh calls it as its --bin. A screenshot path is rewritten into the stage, where the
# app can write it, and fetched back to the path lab-smoke named.
lf_ctl_for() {
    local name="$1" i a cmd local_shot="" base="" prev="" rc
    shift
    [ "${1-}" = ctl ] && shift
    i=$(jq -r --arg n "$name" '.devices | map(.name) | index($n) // empty' "$BUDGETS")
    [ -n "$i" ] || { echo "lab-farm: no device $name" >&2; return 2; }
    lf_load "$i"
    farm_ssh_opts "$LAB_SSH_OPTS"
    lf_mux_opts
    if [ -n "$D_CHROOT" ]; then
        cmd="chroot $(shquote "$LAB_DEVICE_ROOT$D_CHROOT") $(shquote "$D_STAGE/bin/helix-screen") ctl"
    else
        cmd="$(shquote "$LAB_DEVICE_ROOT$D_STAGE/bin/helix-screen") ctl"
    fi
    for a in "$@"; do
        if [ "$prev" = screenshot ] && [ -z "$local_shot" ]; then
            local_shot="$a"; base=$(basename "$a")
            a="$(lf_ap "$D_STAGE/shots/$base")"
        fi
        cmd+=" $(shquote "$a")"
        prev="$a"
    done
    lf_ssh "$cmd"; rc=$?
    if [ "$rc" -eq 0 ] && [ -n "$local_shot" ]; then
        lf_ssh "cat $(shquote "$(lf_hp "$D_STAGE/shots/$base")")" >"$local_shot" || rc=1
    fi
    return "$rc"
}

# One multiplexed connection per device: the walk makes hundreds of short calls.
lf_mux_opts() {
    [ -n "${LAB_MUX_DIR:-}" ] || return 0
    FARM_SSH_OPTS+=(-o ControlMaster=auto -o "ControlPath=$LAB_MUX_DIR/%C" -o ControlPersist=120)
}

# print_stats.state from the device's Moonraker, empty when unreadable.
lf_print_state() {
    curl -fsS --max-time 5 "$D_MR/printer/objects/query?print_stats=state" 2>/dev/null |
        sed -n 's/.*"state": *"\([^"]*\)".*/\1/p'
}
lf_idle() {
    D_STATE=$(lf_print_state)
    lab_in_list "$D_STATE" "$LAB_IDLE_STATES"
}

# Moonraker database namespaces into <dir>/<ns>.json; null for an absent namespace.
lf_db_dump() { # <dir>
    local ns body
    mkdir -p "$1"
    for ns in $LAB_DB_NAMESPACES; do
        body=$(curl -sS --max-time 10 --get --data-urlencode "namespace=$ns" \
            "$D_MR/server/database/item" 2>/dev/null) || return 1
        jq -S '.result.value // null' <<<"$body" >"$1/$ns.json" 2>/dev/null || echo null >"$1/$ns.json"
    done
}

# Put back every key the run changed and delete every key it added, then read again.
lf_db_restore() { # <before dir> <after dir> <log>
    local ns k b a
    for ns in $LAB_DB_NAMESPACES; do
        b="$1/$ns.json"; a="$2/$ns.json"
        cmp -s "$b" "$a" && continue
        while IFS= read -r k; do
            [ -n "$k" ] || continue
            echo "POST $ns $k" >>"$3"
            jq -c --arg ns "$ns" --arg k "$k" '{namespace: $ns, key: $k, value: .[$k]}' "$b" |
                curl -sS --max-time 10 -X POST -H 'Content-Type: application/json' --data @- \
                    "$D_MR/server/database/item" >/dev/null 2>&1 || return 1
        done < <(jq -r --slurpfile a "$a" '(. // {}) as $b | ($a[0] // {}) as $a
                   | $b | keys[] | select($a[.] != $b[.])' "$b")
        while IFS= read -r k; do
            [ -n "$k" ] || continue
            echo "DELETE $ns $k" >>"$3"
            curl -sS --max-time 10 -X DELETE --get --data-urlencode "namespace=$ns" \
                --data-urlencode "key=$k" "$D_MR/server/database/item" >/dev/null 2>&1 || return 1
        done < <(jq -r --slurpfile b "$b" '(. // {}) as $a | ($b[0] // {}) as $b
                   | $a | keys[] as $k | select($b | has($k) | not) | $k' "$a")
    done
}

lf_snapshot() { # <label> <out dir>
    local args=(--ssh "$D_HOST" --out "$2")
    [ -n "$D_PASS_ENV" ] && args+=(--sshpass-env "$D_PASS_ENV")
    [ -n "$D_CHROOT" ] && args+=(--chroot "$D_CHROOT")
    local hostport=${D_MR#*://}
    hostport=${hostport%%/*}
    args+=(--http "${hostport%%:*}")
    [[ "$hostport" == *:* ]] && args+=(--port "${hostport##*:}")
    PLUGIN_SNAP_SSH_OPTS="$LAB_SSH_OPTS" "$LAB_SNAPSHOT" "${args[@]}" "$D_NAME" "$1" 2>/dev/null | tail -n 1
}

# --- the verdict --------------------------------------------------------------------------

ANY_PASS=0; ANY_FAIL=0; ANY_NOTPASS=0; ANY_RESTORE=0
lf_verdict() { # <verdict> <reason>
    local line rss="${D_RSS:--}"
    line=$(printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s' "$(lf_ts)" "$D_NAME" "$1" "$2" \
        "${D_VERSION:-}" "$COMMIT" "$rss" "dev-feature build")
    printf '%s\n' "$line"
    mkdir -p "$D_OUT"
    printf '%s\n' "$line" >"$D_OUT/verdict.tsv"
    printf '%s\n' "$line" >>"$OUT/verdicts.tsv"
    case "$1" in
        PASS|PLANNED) ANY_PASS=1 ;;
        FAIL) ANY_FAIL=1 ;;
        NOT-A-PASS) ANY_NOTPASS=1 ;;
        RESTORE-*) ANY_RESTORE=1 ;;
    esac
    [ -n "$LAB_RESULTS" ] || return 0
    jq -cn --arg ts "$(lf_ts)" --arg device "$D_NAME" --arg verdict "$1" --arg reason "$2" \
        --arg version "${D_VERSION:-}" --arg commit "$COMMIT" --arg rss "$rss" \
        '{ts: $ts, device: $device, verdict: $verdict, reason: $reason, version: $version,
          commit: $commit, rss_kb: (if $rss == "-" then null else ($rss | tonumber) end),
          build: "dev-feature"}' >>"$LAB_RESULTS"
}

# --- claim, restore, quarantine -----------------------------------------------------------

D_CLAIMED=0      # this run holds device:<name>
D_STOPPED=0      # the service is stopped: a restore is owed
D_KEEP_CLAIM=0   # the restore did not verify: the claim stays

lf_release() {
    [ "$D_CLAIMED" = 1 ] || return 0
    D_CLAIMED=0
    [ "$D_KEEP_CLAIM" = 1 ] && return 0
    "$HELIX_CLAIM" release-if-owned-by "$$" "device:$D_NAME" >/dev/null 2>&1
}

lf_quarantine() { # <verdict> <what>
    local text
    text="$1 on $D_NAME ($D_HOST): $2; see $D_OUT"
    echo "$text" >&2
    mkdir -p "$LAB_STATE/quarantine"
    printf '%s %s\n' "$(lf_ts)" "$text" >"$LAB_STATE/quarantine/$D_NAME"
    D_KEEP_CLAIM=1
    "$HELIX_CLAIM" release-if-owned-by "$$" "device:$D_NAME" >/dev/null 2>&1
    "$HELIX_CLAIM" take "device:$D_NAME" lab-smoke --note "$1 $(lf_ts): $2; see $D_OUT" \
        --pid "$$" >/dev/null 2>&1
}

lf_stop_service() {
    case "$D_STOP_VIA" in
        deploy-stop-app)
            lf_ssh 'sh -s' <"$HERE/deploy-stop-app-remote.sh" >/dev/null 2>&1 || return 1
            lf_remote stop true | grep -q '^STOPPED ok' ;;
        moonraker-service)
            curl -fsS --max-time 30 -X POST "$D_MR/machine/services/stop?service=helixscreen" >/dev/null 2>&1 || return 1
            lf_remote stop true | grep -q '^STOPPED ok' ;;
        *)  lf_remote stop "$D_STOP" | grep -q '^STOPPED ok' ;;
    esac
}

# The command that starts the service, as a device shell command.
lf_start_cmd() {
    case "$D_STOP_VIA" in
        moonraker-service) printf 'true' ;;
        *) printf '%s' "$D_START" ;;
    esac
}

# lf_restore [now]: bring the service back and prove the printer is as it was. Sets
# RESTORE_STATE ok | pending | failed and RESTORE_WHAT.
lf_restore() {
    local now="${1:-}" started=$SECONDS waited=0 out what=() drm="" pid
    RESTORE_STATE=ok; RESTORE_WHAT=""
    if [ "$now" != now ]; then
        while ! lf_idle; do
            waited=$((SECONDS - started))
            if [ "$waited" -ge "$LAB_RESTORE_WAIT" ]; then
                RESTORE_STATE=pending
                RESTORE_WHAT="printer busy (print_stats.state=${D_STATE:-unreadable}) for ${waited}s; staged app left running"
                lf_remote kick "$D_STAGE" "$LAB_DEADMAN" >/dev/null
                return 0
            fi
            lf_log "$D_NAME busy (${D_STATE:-unreadable}); restore waits ${LAB_RESTORE_POLL}s"
            lf_remote kick "$D_STAGE" "$((LAB_DEADMAN + LAB_RESTORE_POLL))" >/dev/null
            sleep "$LAB_RESTORE_POLL"
        done
    fi
    [ -n "${D_DEADMAN:-}" ] && lf_remote disarm "$D_STAGE" "$D_DEADMAN" >/dev/null
    out=$(lf_remote killstage "$D_STAGE" "${D_LAUNCHER:-}")
    [ "$out" = "KILLED ok" ] || what+=("staged app would not stop")
    if [ "$D_STOP_VIA" = moonraker-service ]; then
        curl -fsS --max-time 30 -X POST "$D_MR/machine/services/start?service=helixscreen" >/dev/null 2>&1 ||
            what+=("Moonraker refused the service start")
    fi
    out=$(lf_remote start "$(lf_start_cmd)" "$D_INSTALL" "$LAB_STABLE" "$LAB_START_WAIT")
    case "$out" in
        "START "[0-9]*) pid=${out#START } ;;
        *) what+=("service start: ${out:-no answer}") ;;
    esac
    if [ -n "${D_DRM_HOLDER:-}" ]; then
        drm=$(lf_remote drmrelease "$D_DRM" "$D_INSTALL" "$LAB_DRM_WAIT" "$D_DRM_HOLDER")
        [ "$drm" = "DRM held-by-app" ] || lf_log "$D_NAME: the restored app did not open $D_DRM; hold released"
        D_DRM_HOLDER=""
    fi
    D_STOPPED=0
    lf_inventory "$D_OUT/after" || what+=("after-inventory unreadable")
    if [ -f "$D_OUT/after/manifest.txt" ] && ! cmp -s "$D_OUT/before/manifest.txt" "$D_OUT/after/manifest.txt"; then
        diff "$D_OUT/before/manifest.txt" "$D_OUT/after/manifest.txt" >"$D_OUT/after/manifest.diff"
        what+=("install manifest differs ($(grep -c '^[<>]' "$D_OUT/after/manifest.diff") lines, after/manifest.diff)")
    fi
    [ "$(cat "$D_OUT/after/version.txt" 2>/dev/null)" = "$D_VERSION" ] || what+=("installed version differs")
    if [ -n "${pid:-}" ] && [ "$(cat "$D_OUT/after/app.txt" 2>/dev/null)" != "$pid" ]; then
        what+=("the running app is not the install's")
    fi
    if lf_db_dump "$D_OUT/after/db"; then
        if ! lf_db_restore "$D_OUT/before/db" "$D_OUT/after/db" "$D_OUT/after/db-restore.log"; then
            what+=("Moonraker database restore failed")
        elif ! lf_db_dump "$D_OUT/after/db-final" ||
            ! diff -r "$D_OUT/before/db" "$D_OUT/after/db-final" >/dev/null; then
            what+=("Moonraker database differs after the restore")
        fi
    else
        what+=("Moonraker database unreadable")
    fi
    if [ -n "${D_SNAP_BEFORE:-}" ]; then
        local after_snap
        after_snap=$(lf_snapshot lab-after "$D_OUT/after/plugin-state")
        if [ -z "$after_snap" ] ||
            ! "$LAB_SNAPSHOT" --diff "$D_SNAP_BEFORE" "$after_snap" >"$D_OUT/after/plugin-state.diff" 2>&1; then
            what+=("plugin-state snapshot differs (after/plugin-state.diff)")
        fi
    fi
    out=$(lf_remote rmstage "$D_STAGE")
    [ "$out" = "RMSTAGE ok" ] || what+=("stage dir $D_STAGE remains")
    if [ "${#what[@]}" -gt 0 ]; then
        RESTORE_STATE=failed
        RESTORE_WHAT=$(IFS=';'; echo "${what[*]}" | sed 's/;/; /g')
    fi
}

# Reports a restore that did not verify; 0 when it did.
lf_restore_verdict() {
    case "$RESTORE_STATE" in
        ok) return 0 ;;
        pending)
            # The staged app stays for the print; the dead-man timer, still armed, is what
            # brings the service back if nobody does.
            D_STOPPED=0
            lf_quarantine "RESTORE PENDING" "$RESTORE_WHAT"
            lf_verdict RESTORE-PENDING "$RESTORE_WHAT" ;;
        *)
            local state
            state=$(lf_remote state "$D_STAGE" "$D_INSTALL")
            lf_quarantine "RESTORE FAILED" "$RESTORE_WHAT; ${state:-device state unreadable}"
            lf_verdict RESTORE-FAILED "$RESTORE_WHAT; ${state:-device state unreadable}" ;;
    esac
    return 1
}

lf_on_exit() {
    local rc=$?
    trap - EXIT INT TERM
    if [ "$D_STOPPED" = 1 ]; then
        lf_log "$D_NAME: interrupted with the service stopped; restoring"
        if lf_idle; then lf_restore now; else
            RESTORE_STATE=pending
            RESTORE_WHAT="interrupted while the printer is busy; staged app left running, dead-man armed"
        fi
        lf_restore_verdict || rc=5
    fi
    lf_release
    return "$rc"
}

# lf_inventory <dir>: app, version and manifest of the install. 1 when unreadable.
lf_inventory() {
    local out
    mkdir -p "$1"
    out=$(lf_remote inventory "$D_INSTALL") || true
    [ -n "$out" ] || return 1
    sed -n 's/^APP \([0-9]*\) .*/\1/p' <<<"$out" >"$1/app.txt"
    sed -n 's/^APP [0-9]* //p' <<<"$out" >"$1/exe.txt"
    sed -n 's/^VERSION //p' <<<"$out" >"$1/version.txt"
    sed -n 's/^M //p' <<<"$out" >"$1/manifest.txt"
}

# --- one device ---------------------------------------------------------------------------

lf_device() { # <row index>
    local out rc reason walk_rc pid free need
    lf_load "$1"
    farm_ssh_opts "$LAB_SSH_OPTS"
    lf_mux_opts
    D_OUT="$OUT/$D_NAME"; D_VERSION=""; D_RSS=""; D_DEADMAN=""; D_LAUNCHER=""; D_DRM_HOLDER=""
    D_SNAP_BEFORE=""; D_KEEP_CLAIM=0; D_STOPPED=0; D_CLAIMED=0
    mkdir -p "$D_OUT"
    lf_log "$D_NAME ($D_HOST)"

    if [ -f "$LAB_STATE/quarantine/$D_NAME" ]; then
        lf_verdict SKIPPED "quarantined: $(cat "$LAB_STATE/quarantine/$D_NAME")"; return
    fi
    if [ -n "$D_PASS_ENV" ] && [ -z "${!D_PASS_ENV:-}" ]; then
        lf_verdict NOT-A-PASS "password_env $D_PASS_ENV is not set"; return
    fi
    if ! lf_ssh true >/dev/null 2>&1; then
        lf_verdict SKIPPED "unreachable over ssh"; return
    fi
    if [ -z "$D_MR" ]; then
        D_MR=$(mkdir -p "$D_OUT/cfg" && lf_remote config "$D_INSTALL" settings.json >"$D_OUT/cfg/settings.json" &&
            lab_config_moonraker "$D_OUT/cfg")
        [ -n "$D_MR" ] || { lf_verdict SKIPPED "no Moonraker named in the row or the device's settings"; return; }
    fi
    if ! lf_idle; then
        lf_verdict SKIPPED "printer not idle (print_stats.state=${D_STATE:-unreadable})"; return
    fi
    if ! out=$("$HELIX_CLAIM" take "device:$D_NAME" lab-smoke --note "$D_HOST, Moonraker $D_MR" --pid "$$" 2>&1); then
        lf_verdict SKIPPED "claimed by another session: $(tr '\n' ' ' <<<"$out")"; return
    fi
    D_CLAIMED=1

    # Inventory: what the printer is now, the yardstick of the restore.
    if ! lf_inventory "$D_OUT/before" || [ ! -s "$D_OUT/before/app.txt" ]; then
        lf_verdict SKIPPED "no running HelixScreen to inventory"; lf_release; return
    fi
    D_VERSION=$(cat "$D_OUT/before/version.txt")
    local exe
    exe=$(cat "$D_OUT/before/exe.txt")
    if [ "$exe" != "$(lf_hp "$D_INSTALL")/bin/helix-screen" ] && [ "$exe" != "$D_INSTALL/bin/helix-screen" ]; then
        lf_verdict SKIPPED "the app runs from $exe, not the row's install_dir $D_INSTALL"; lf_release; return
    fi
    lf_remote config "$D_INSTALL" settings.json >"$D_OUT/before/settings.json"
    if [ "$D_CAMERA_FORBIDDEN" = true ] &&
        jq -e '[.. | objects | select(.id? == "camera" and (.enabled // true))] | length > 0' \
            "$D_OUT/before/settings.json" >/dev/null 2>&1; then
        lf_verdict SKIPPED "camera on layout"; lf_release; return
    fi
    if ! lf_db_dump "$D_OUT/before/db"; then
        lf_verdict SKIPPED "Moonraker database unreadable"; lf_release; return
    fi
    D_SNAP_BEFORE=$(lf_snapshot lab-before "$D_OUT/before/plugin-state")
    [ -n "$D_SNAP_BEFORE" ] || { lf_verdict NOT-A-PASS "plugin-state snapshot failed"; lf_release; return; }

    if [ "$DRY_RUN" = 1 ]; then
        printf '%s plan: stage %s at %s:%s, stop (%s: %s), launch, walk %s, restore (%s), verify against %s\n' \
            "$D_NAME" "$PAYLOAD_DIR/$D_PLATFORM.tar" "$D_HOST" "$D_STAGE" "$D_STOP_VIA" "${D_STOP:-}" \
            "$LAB_SOCK" "$(lf_start_cmd)" "$D_OUT/before"
        lf_verdict PLANNED "dry run: checks passed, nothing stopped"
        lf_release; return
    fi

    # Stage beside the install. The service is still running; a failure here only removes
    # the stage.
    need=$(( $(stat -c %s "$PAYLOAD_DIR/$D_PLATFORM.tar") / 1024 * 2 ))
    free=$(lf_remote space "$D_STAGE")
    if [ -z "$free" ] || [ "$free" -lt "$need" ]; then
        lf_verdict NOT-A-PASS "not enough space for the stage (${free:-unknown} KB free, $need KB needed)"
        lf_release; return
    fi
    if ! lf_ssh "mkdir -p $(shquote "$(lf_hp "$D_STAGE")") && cd $(shquote "$(lf_hp "$D_STAGE")") && tar -xf -" \
        <"$PAYLOAD_DIR/$D_PLATFORM.tar" >/dev/null 2>&1; then
        lf_remote rmstage "$D_STAGE" >/dev/null
        lf_verdict NOT-A-PASS "payload upload failed"; lf_release; return
    fi
    out=$(lf_remote prepare "$D_STAGE" "$D_INSTALL" "$(lf_config_list HELIX_USER_CONFIG_FILES)" \
        "$(lf_config_list HELIX_USER_CONFIG_DIRS)")
    if [ "$out" != "PREPARE ok" ]; then
        lf_remote rmstage "$D_STAGE" >/dev/null
        lf_verdict NOT-A-PASS "stage: ${out:-no answer}"; lf_release; return
    fi

    if ! lf_idle; then
        lf_remote rmstage "$D_STAGE" >/dev/null
        lf_verdict SKIPPED "printer not idle before the stop (print_stats.state=${D_STATE:-unreadable})"
        lf_release; return
    fi
    if [ -n "$D_DRM" ]; then
        D_DRM_HOLDER=$(lf_remote drmhold "$D_DRM" "$((LAB_DEADMAN + LAB_RESTORE_WAIT))" | sed -n 's/^DRMHOLD //p')
    fi
    D_STOPPED=1
    if ! lf_stop_service; then
        lf_restore now
        lf_restore_verdict && lf_verdict NOT-A-PASS "the service did not stop"
        lf_release; return
    fi

    out=$(lf_remote launch "$D_STAGE" "$D_DRM")
    D_LAUNCHER=$(sed -n 's/^LAUNCHER //p' <<<"$out")
    pid=$(sed -n 's/^APP \([0-9][0-9]*\)$/\1/p' <<<"$out")
    D_DEADMAN=$(lf_remote arm "$D_STAGE" "$LAB_DEADMAN" "$LAB_DEADMAN_TICK" "$(lf_start_cmd)" | sed -n 's/^ARMED \([0-9]*\)$/\1/p')
    local waited=0 pong=0
    if [ -n "$pid" ]; then
        while [ "$waited" -lt "$LAB_PING_WAIT" ]; do
            lf_ctl_for "$D_NAME" ctl --json -s "$LAB_SOCK" ping 2>/dev/null | grep -q pong && { pong=1; break; }
            sleep 2; waited=$((waited + 2))
        done
    fi
    if [ "$pong" = 0 ]; then
        lf_restore now
        lf_restore_verdict && lf_verdict NOT-A-PASS "the staged app never answered ping"
        lf_release; return
    fi

    # The walk, from here; its ctl runs on the device through the wrapper.
    local wrapper="$D_OUT/ctl"
    printf '#!/usr/bin/env bash\nexec %q --ctl-for %q "$@"\n' "$SELF" "$D_NAME" >"$wrapper"
    chmod +x "$wrapper"
    if lf_idle; then
        "$LAB_SMOKE" --bin "$wrapper" --moonraker "$D_MR" --out "$D_OUT/walk" "$LAB_SOCK" \
            >"$D_OUT/walk.log" 2>&1
        walk_rc=$?
    else
        walk_rc=3
    fi
    case "$walk_rc" in
        0) reason="every screen passed" ;;
        1) reason="walk failed: $(grep -m1 'FIRST FAILURE' "$D_OUT/walk.log" | sed 's/.*FIRST FAILURE: //')" ;;
        3) reason="printer busy during the walk" ;;
        *) reason="lab-smoke exit $walk_rc (not a pass)" ;;
    esac

    if [ "$RSS" = 1 ]; then
        ( lf_ctl_for "$D_NAME" ctl --json -s "$LAB_SOCK" navigate home ) >/dev/null 2>&1
        sleep "$SETTLE"
        D_RSS=$(lf_remote rss "$pid")
    fi

    lf_restore
    lf_restore_verdict || { lf_release; return; }
    case "$walk_rc" in
        0) lf_verdict PASS "$reason" ;;
        1) lf_verdict FAIL "$reason" ;;
        3) lf_verdict SKIPPED "$reason" ;;
        *) lf_verdict NOT-A-PASS "$reason" ;;
    esac
    lf_release
}

# --- the payloads, checked before any device is contacted ------------------------------------

lf_check_payload() { # <platform>
    local tar="$PAYLOAD_DIR/$1.tar" n
    [ -f "$tar" ] || { echo "lab-farm: no payload $tar (make lab-payload LAB_PLATFORM=$1)" >&2; return 1; }
    if [ "$(tar -xOf "$tar" bin/.build-features 2>/dev/null | sed -n 's/^remote_control=//p')" != yes ]; then
        echo "lab-farm: $tar is not a dev-feature build (bin/.build-features lacks remote_control=yes)" >&2
        return 1
    fi
    n=$(tar -xOf "$tar" bin/helix-screen 2>/dev/null | LC_ALL=C grep -a -c -F -- "${COMMIT:0:7}")
    if [ "${n:-0}" -eq 0 ]; then
        echo "lab-farm: $tar was not built from $COMMIT (its version lacks ${COMMIT:0:7})" >&2
        return 1
    fi
}

lf_main() {
    local devices="" i name idx rows=() plats=() p
    OUT=""; PAYLOAD_DIR="build/lab"; RSS=0; DRY_RUN=0; COMMIT=""
    while [ $# -gt 0 ]; do
        case "$1" in
            --devices) devices="${2-}"; shift 2 ;;
            --out) OUT="${2-}"; shift 2 ;;
            --payload-dir) PAYLOAD_DIR="${2-}"; shift 2 ;;
            --rss) RSS=1; shift ;;
            --dry-run) DRY_RUN=1; shift ;;
            -h|--help) lf_usage; return 0 ;;
            -*) echo "lab-farm: unknown option $1" >&2; lf_usage; return 2 ;;
            *) [ -z "$COMMIT" ] || { lf_usage; return 2; }; COMMIT="$1"; shift ;;
        esac
    done
    [ -n "$COMMIT" ] || { lf_usage; return 2; }
    command -v jq >/dev/null || { echo "lab-farm: jq is required" >&2; return 2; }
    [ -f "$BUDGETS" ] || { echo "lab-farm: no device file at $BUDGETS" >&2; return 2; }
    COMMIT=$(git -C "$HERE/.." rev-parse --verify -q "$COMMIT^{commit}" 2>/dev/null || printf '%s' "$COMMIT")
    [[ "$COMMIT" =~ ^[0-9a-f]{7,40}$ ]] || { echo "lab-farm: $COMMIT is not a commit" >&2; return 2; }

    if [ -n "$devices" ]; then
        for name in ${devices//,/ }; do
            idx=$(jq -r --arg n "$name" '.devices | map(.name) | index($n) // empty' "$BUDGETS")
            [ -n "$idx" ] && [ "$(jq -r ".devices[$idx].lab != null" "$BUDGETS")" = true ] ||
                { echo "lab-farm: no lab device named $name" >&2; return 2; }
            rows+=("$idx")
        done
    else
        while IFS= read -r i; do rows+=("$i"); done < <(jq -r '.devices | to_entries[] | select(.value.lab != null) | .key' "$BUDGETS")
    fi
    [ "${#rows[@]}" -gt 0 ] || { echo "lab-farm: no lab devices" >&2; return 2; }
    for i in "${rows[@]}"; do
        p=$(lf_lab "$i" platform)
        [ -n "$p" ] && [ -n "$(lf_lab "$i" install_dir)" ] && [ -n "$(lf_lab "$i" stage_dir)" ] ||
            { echo "lab-farm: row $(lf_field "$i" name) needs lab.platform, install_dir and stage_dir" >&2; return 2; }
        lab_in_list "$p" "${plats[*]:-}" || plats+=("$p")
    done
    for p in "${plats[@]}"; do lf_check_payload "$p" || return 2; done

    [ -n "$OUT" ] || OUT="./lab-farm-$(date -u +%Y%m%dT%H%M%SZ)"
    mkdir -p "$OUT" || { echo "lab-farm: cannot create $OUT" >&2; return 2; }
    OUT=$(cd "$OUT" && pwd)
    LAB_MUX_DIR=$(mktemp -d /tmp/labfarm.XXXXXX) && export LAB_MUX_DIR
    D_NAME=""; D_STOPPED=0; D_CLAIMED=0
    trap 'lf_on_exit; rc=$?; rm -rf "$LAB_MUX_DIR"; exit "$rc"' EXIT
    trap 'exit 130' INT TERM

    for i in "${rows[@]}"; do lf_device "$i"; done

    if [ "$ANY_RESTORE" = 1 ]; then return 5; fi
    if [ "$ANY_FAIL" = 1 ]; then return 1; fi
    if [ "$ANY_NOTPASS" = 1 ]; then return 2; fi
    if [ "$ANY_PASS" = 1 ]; then return 0; fi
    return 3
}

if [ "${1-}" = --ctl-for ]; then
    shift
    name="${1-}"; shift
    [ "${1-}" = -- ] && shift
    lf_ctl_for "$name" "$@"
    exit $?
fi
lf_main "$@"
exit $?
