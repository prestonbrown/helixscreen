#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Lab smoke farm runner (#1910): walk a dev-feature build of one commit with lab-smoke.sh on
# each lab printer, then leave every printer exactly as it was.
#
#   scripts/lab-farm.sh [--devices NAME,...] [--out DIR] [--payload-dir DIR] [--rss] [--perf] [--dry-run] <commit>
#
# The build is STAGED, never deployed. Per printer: stage the payload in <parent>/helix-lab
# beside the install (the row's lab.stage_dir), stop the service, run the staged launcher
# against copies of the live config files, walk it, kill it, start the service again. The
# install tree, settings.json and helixscreen.env are only ever read, and a manifest of the
# install (every file's checksum, every link and its target's checksum) taken right before the
# stop and again once the staged app is gone, before the service starts, proves it. The staged
# copy carries no helix-watchdog, no platform/hooks.sh and no moonraker-plugin: the launcher
# arms no rollback guard and runs no platform start hook, and the app's plugin self-heal finds
# no install.sh to relink Moonraker's plugin with. The verdict covers the dev-feature build of
# the commit, not the package or the install path.
#
# Devices are the rows of config/perf_budgets.json, plus those of config/perf_budgets.local.json
# when it exists (untracked: rows naming private hosts), that carry a "lab" object:
#   platform           payload name: <payload-dir>/<platform>.tar (make lab-payload LAB_PLATFORM=...)
#   install_dir        the install, as the app sees it (inside chroot when there is one)
#   stage_dir          <dir>/helix-lab: same disk as the install, never RAM, never inside it
#   moonraker          http://HOST:PORT; empty reads moonraker_host from the device's settings
#   chroot             overrides the row's chroot
#   service_stop/start override the row's commands
#   stop_via           row (default) | deploy-stop-app (scripts/deploy-stop-app-remote.sh,
#                      start = service_start) | moonraker-service (Moonraker's service API, asked
#                      on the device at 127.0.0.1 so the dead-man timer can use it too; it needs
#                      helixscreen in moonraker.asvc, which the installer writes, 127.0.0.1 in
#                      [authorization] trusted_clients, and curl or a wget with --post-data on
#                      the device, which the stage step checks)
#   drm_hold           a DRM device held open from before the stop until the restored app has it
#   mock_print         true: --perf runs the mock print here although the board is under
#                      LAB_PERF_MIN_PRINT_KB (someone watched one)
#   camera_forbidden   true: a camera widget on the home layout, or settings that cannot be
#                      read, skip the device
#
# Every printer-side command is BusyBox sh. lab-smoke.sh runs here, on the runner host: its
# --bin is a wrapper that runs `helix-screen ctl` of the stage on the device over ssh, and its
# idle check asks the printer's Moonraker over the LAN.
#
# Never while printing: print_stats.state must read standby, complete, cancelled or error
# before the claim, right before the stop, before the walk, and before the restore; anything
# else, unreadable included, is busy. Busy before the stop skips the device untouched, and so
# does a set FlashForge PA-sweep driver latch (output_pin enable_pin_tmc_x/_y not 0, asked at
# the same two points) or settings older than config_version 35. Busy at restore time leaves the staged app (a working UI) for the print and polls every
# LAB_RESTORE_POLL seconds up to LAB_RESTORE_WAIT, then restores; past that bound, or on a
# signal while it waits, it is RESTORE-PENDING.
#
# A dead-man timer runs on the device, armed in the same call that stops the service: unless
# the runner extends or disarms it in time, it kills every process of the stage and, when no
# app runs from the stage or the install, starts the service. It never swaps the UI during a
# print: when Moonraker reads printing or paused it re-arms for LAB_DEADMAN_DEFER seconds
# instead, up to LAB_DEADMAN_DEFER_CAP in all (it fires as before when neither curl nor wget
# can ask). It asks Moonraker at 127.0.0.1 unless the row's Moonraker is another host (a
# display with no printer of its own). It also waits while a service command still runs. The runner extends it
# while the walk runs (up to LAB_WALK_CAP seconds) and at every step of the restore, checks
# each extension, and disarms it only once the service's app is up. Every service command on
# the device runs detached and bounded by LAB_SVC_TIMEOUT; a board without setsid is skipped.
# A stop that times out has its whole process group killed, but the service manager may still
# be stopping the app, so the runner waits up to LAB_STOP_DRAIN for the app to exit before it
# starts the service, and a start counts only when an app that did not run before the stop
# comes up. A start that times out loses only its own shell, never the launcher it forked.
#
# Signals: INT, TERM and HUP wait until a restore ends, and during the restore the runner's
# own ssh and curl calls run in a session of their own, so a Ctrl-C to the terminal's process
# group cannot cut a start in flight. A kill of the whole cgroup (systemctl stop of a unit
# running this) reaches them anyway; the dead-man timer is what covers that case.
#
# The staged app runs on its own copies: HELIX_CONFIG_DIR, HELIX_DATA_DIR, the cache, temp and
# log paths and HOME all point into the stage, and HELIX_SERVICE_RESTARTS keeps it from running
# the startup relink that would turn the copies into links to the real printer_data files.
# The real files behind the install's config links are checked right after the launch and
# after the walk; a change stops the stage at once and is a restore failure.
#
# The baseline of the restore is taken after the stop, so what the service writes while it
# stops (its log, a settings save) is part of it. The restore, in order: kill the staged app;
# compare the install manifest, the config link targets and the app's config backups with the
# baseline (a changed backup or link target is written back from a copy checked against its
# checksum);
# put back the Moonraker database keys the staged app changed, only where nobody changed them
# since; then start the service and check its app runs from the install. The database items
# are every namespace the app writes, and the two name keys it writes for Mainsail and Fluidd.
#
# --perf, after the walk and inside the same stop: the walked app is killed and fresh mock
# instances of the staged build are measured (lib/perf_measure.sh): CPU idle, in a mock print
# and in one with animations off, and resident memory and its peak after start, after a tour
# of the main screens and at the end of the print samples. Each is compared with the row's
# budgets; <out>/<device>/perf.json and one LAB_RESULTS record of kind "perf" hold them, and
# <out>/perf.txt a line per one over budget or unmeasured. It adds about 3 minutes a device
# (about 1 on a build with no mock). Printing is asked again before each phase; a print that
# started meanwhile gets the staged app back before the restore waits for it, and that
# device's record reads SKIPPED, with no effect on the exit code.
#
# Results: <out>/<device>/ holds before/ and after/ (manifest, version, Moonraker database
# items, plugin-state snapshot), walk/ (lab-smoke's summary.tsv and PNGs), app.log and
# launcher.log (the staged app's log and its launcher's output, the last LAB_APP_LOG_MAX bytes
# of each, kept before the stage goes) and verdict.tsv:
#   <utc> <device> PASS|FAIL|NOT-A-PASS|SKIPPED|RESTORE-FAILED|RESTORE-PENDING <reason> <installed version> <commit> <rss_kb|-> dev-feature build
#
#   0  every device that ran passed, and at least one ran
#   1  a walk failed or a measurement was over budget on at least one device
#   2  not a pass: bad arguments or payload, missing credentials, a stage or launch failure,
#      lab-smoke exit 2, 4 or 64, a phase that gave no usable sample
#   3  every selected device was skipped (offline, busy, claimed, quarantined, install
#      mismatch, camera, unreadable database or backup)
#   5  a restore failed or is pending: a printer is not as it was. The device's claim is kept
#      and $LAB_STATE/quarantine/<device> refuses it until someone deletes the file
#   130 interrupted (after any restore in progress finished); 5 still outranks it
# Precedence 5, 1, 2, 0; 3 only when nothing ran.
#
# Environment: BUDGETS, LAB_SSH_OPTS (extra ssh options), each row's password_env, LAB_RESULTS
# (a JSONL file to append one record per device to), LAB_STATE (quarantine dir parent),
# LAB_RESTORE_WAIT (21600 s), LAB_RESTORE_POLL (60 s), LAB_DEADMAN (1800 s), LAB_DEADMAN_DEFER
# (300 s), LAB_DEADMAN_DEFER_CAP (86400 s of waiting out prints in all), LAB_WALK_CAP (7200 s), LAB_RESTORE_DEADLINE (120 s, the dead-man's bound during a
# restore), LAB_KICK_MARGIN (60 s), LAB_SVC_TIMEOUT (60 s), LAB_STOP_DRAIN (120 s for the app
# to exit after a stop that timed out), LAB_KILL_WAIT (10 s), LAB_APP_LOG_MAX (2097152 bytes
# of each staged log kept), LAB_LOG_ROOM_KB (8192 KB free beyond the payload for those logs),
# SETTLE
# (30 s, --rss and --perf), LAB_PERF_WINDOW (10 s), LAB_PERF_SAMPLES (2), LAB_PERF_TOUR_PAUSE
# (2 s on each screen), LAB_PERF_MIN_PRINT_KB (131072: a board with less memory gets no mock
# print under --perf; empty for no floor), LAB_PING_WAIT (60 s), LAB_START_WAIT (30 s for the restored app to appear),
# LAB_LAUNCH_WAIT (30 s for the staged one),
# LAB_STABLE (20 s it must then stay up), LAB_DRM_WAIT (60 s for it to open the DRM device).
# Test hooks: LAB_DEVICE_ROOT reads that directory as the device's "/"; LAB_SMOKE,
# LAB_SNAPSHOT, HELIX_CLAIM and LAB_DEPLOY_STOP_SCRIPT name the walk, the snapshot tool, the
# claim tool and the systemd stop script. With LAB_DEVICE_ROOT set, LAB_FAKE_CLOCK_FILE names
# a file holding the epoch second every deadline here and on the device is measured against
# (lf_now, now), so a test moves time itself instead of racing a timer.
# LAB_TEST_FAIL_AT=walk|verdict|restore makes the runner fail as an unbound name would: after
# the walk, after the device's verdict, or inside the restore the EXIT trap runs.
#
# Run it from thelio's main checkout: helix-claim's claims live in that repository, where the
# sessions holding devices look. A frozen copy of one commit (git archive <sha> scripts config
# moonraker-plugin: plugin-state-snapshot.sh reads moonraker-plugin/install.sh) keeps edits to
# the checkout away from a running shell; run it with the main checkout as the working
# directory, so its claims still land there.

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SELF="$HERE/$(basename "${BASH_SOURCE[0]}")"
BUDGETS="${BUDGETS:-$HERE/../config/perf_budgets.json}"
LAB_SMOKE="${LAB_SMOKE:-$HERE/lab-smoke.sh}"
LAB_SNAPSHOT="${LAB_SNAPSHOT:-$HERE/plugin-state-snapshot.sh}"
HELIX_CLAIM="${HELIX_CLAIM:-$HERE/helix-claim}"
LAB_DEPLOY_STOP_SCRIPT="${LAB_DEPLOY_STOP_SCRIPT:-$HERE/deploy-stop-app-remote.sh}"
LAB_STATE="${LAB_STATE:-${XDG_STATE_HOME:-$HOME/.local/state}/helix-lab-farm}"
LAB_RESULTS="${LAB_RESULTS:-}"
LAB_RESTORE_WAIT="${LAB_RESTORE_WAIT:-21600}"
LAB_RESTORE_POLL="${LAB_RESTORE_POLL:-60}"
LAB_RESTORE_DEADLINE="${LAB_RESTORE_DEADLINE:-120}"
LAB_KICK_MARGIN="${LAB_KICK_MARGIN:-60}"
LAB_DEADMAN="${LAB_DEADMAN:-1800}"
LAB_DEADMAN_DEFER="${LAB_DEADMAN_DEFER:-300}"
LAB_DEADMAN_DEFER_CAP="${LAB_DEADMAN_DEFER_CAP:-86400}"
LAB_DEADMAN_TICK="${LAB_DEADMAN_TICK:-5}"
LAB_WALK_CAP="${LAB_WALK_CAP:-7200}"
LAB_SVC_TIMEOUT="${LAB_SVC_TIMEOUT:-60}"
LAB_STOP_DRAIN="${LAB_STOP_DRAIN:-120}"
LAB_KILL_WAIT="${LAB_KILL_WAIT:-10}"
LAB_APP_LOG_MAX="${LAB_APP_LOG_MAX:-2097152}"
LAB_LOG_ROOM_KB="${LAB_LOG_ROOM_KB:-8192}"
LAB_PING_WAIT="${LAB_PING_WAIT:-60}"
LAB_STABLE="${LAB_STABLE:-20}"
LAB_START_WAIT="${LAB_START_WAIT:-30}"
LAB_LAUNCH_WAIT="${LAB_LAUNCH_WAIT:-30}"
LAB_DRM_WAIT="${LAB_DRM_WAIT:-60}"
SETTLE="${SETTLE:-30}"
LAB_PERF_WINDOW="${LAB_PERF_WINDOW:-10}"
LAB_PERF_SAMPLES="${LAB_PERF_SAMPLES:-2}"
LAB_PERF_TOUR_PAUSE="${LAB_PERF_TOUR_PAUSE:-2}"
# The peak of a mock print on a device build is unmeasured, so the small boards go without one.
LAB_PERF_MIN_PRINT_KB="${LAB_PERF_MIN_PRINT_KB-131072}"
export LAB_DEVICE_ROOT="${LAB_DEVICE_ROOT:-}"
LAB_CLOCK=""
[ -n "$LAB_DEVICE_ROOT" ] && LAB_CLOCK="${LAB_FAKE_CLOCK_FILE:-}"
# The epoch second the runner's own bounds are measured against (LAB_CLOCK in tests).
lf_now() { if [ -n "$LAB_CLOCK" ]; then cat "$LAB_CLOCK"; else date +%s; fi; }
export LAB_SSH_OPTS="${LAB_SSH_OPTS:-}"
LAB_SOCK=/tmp/helix-lab.sock
# Every Moonraker database item the app writes: a whole namespace, or namespace:key for the
# keys it writes into another client's namespace. webcams holds Moonraker's webcam list,
# which the remote-screen webcam sync posts to and deletes from at connect.
LAB_DB_ITEMS="helix-screen helixscreen lane_data webcams helix-screen-afc-overrides helix-screen-hh-overrides
helix-screen-ifs-overrides helix-screen-ace-overrides helix-screen-spool-tags helix_photos mainsail:general.printername
fluidd:general.instanceName"
# The app's rolling config backups (include/app_constants.h): the StateDirectory copy and the
# $HOME fallback. The staged app runs with HOME in the stage, so only the first can change.
LAB_BACKUP_FILES="/var/lib/helixscreen/settings.json.backup /var/lib/helixscreen/helixscreen.env.backup"
# plugin-state-snapshot.sh sections compared after the run: all but summary.txt, whose print
# state, warnings and log lines move on their own.
LAB_SNAPSHOT_SECTIONS="paths.txt components_ls.txt gcodes_ls.txt backups.txt units.txt checksums.txt"

# shellcheck source=lib/farm_devices.sh
. "$HERE/lib/farm_devices.sh"
# shellcheck source=lib/printer_side.sh
. "$HERE/lib/printer_side.sh"
# lab_config_moonraker, lab_in_list and LAB_IDLE_STATES: one definition of "idle".
# shellcheck source=lab-smoke.sh
. "$HERE/lab-smoke.sh"
# shellcheck source=lib/perf_measure.sh
. "$HERE/lib/perf_measure.sh"

lf_ts() { date -u +%Y-%m-%dT%H:%M:%SZ; }
lf_log() { echo "[$(date -u +%H:%M:%S)] lab-farm: $*" >&2; }
lf_usage() { sed -n '7p' "$SELF" | sed 's/^# \{0,1\}//' >&2; }
lf_max() { if [ "$1" -gt "$2" ]; then echo "$1"; else echo "$2"; fi; }

# The user config files and dirs the stage copies: the installer's own list.
lf_config_list() { # <variable name>
    sed -n "s/^$1=\"\(.*\)\"\$/\1/p" "$HERE/../config/restore-user-config.sh"
}

# lf_stage_bad <stage> <install>: why a stage dir is unsafe, or nothing. The stage is removed
# with rm -rf, so it is never /, never the install, never inside it or around it, and always
# a dir named helix-lab. The printer-side half applies the same rule (stage_bad).
lf_stage_bad() {
    local s="${1%/}" i="${2%/}"
    case "$s" in /*) ;; *) echo "stage_dir $1 is not absolute"; return ;; esac
    [ "${s##*/}" = helix-lab ] || { echo "stage_dir $1 is not named helix-lab"; return; }
    [ "$s" != "$i" ] || { echo "stage_dir $1 is the install"; return; }
    case "$i/" in "$s/"*) echo "stage_dir $1 contains the install"; return ;; esac
    case "$s/" in "$i/"*) echo "stage_dir $1 is inside the install"; return ;; esac
}

# --- the printer-side half ----------------------------------------------------------------
# One verb per ssh call, read from stdin by `sh -s -- <verb> <args>`. R is the device's "/"
# (empty on a device). A path "as the app sees it" is inside the chroot when there is one;
# hp() prefixes it with R and the chroot to name it from the host. A dropped connection must
# not stop a verb halfway, so HUP is ignored throughout.
read -r -d '' LAB_REMOTE <<'REMOTE_EOF'
set -u
trap '' HUP
HELIX_PROC_ROOT="$R/proc"
# The ctl socket of a --perf instance, as the app sees it.
PERF_SOCK=/tmp/helix-lab-perf.sock
verb="$1"; shift

hp() { printf '%s%s%s' "$R" "$CHROOT" "$1"; }
# The epoch second every deadline is measured against: CLOCK names a file holding it in tests.
now() { if [ -n "${CLOCK:-}" ]; then cat "$CLOCK"; else date +%s; fi; }
# A path the app is given: chroot-relative under a chroot, else from the host (with R).
ap() { if [ -n "$CHROOT" ]; then printf '%s' "$1"; else printf '%s%s' "$R" "$1"; fi; }

stage_bad() { # <stage> <install>: the runner's lf_stage_bad, in sh
    _s="${1%/}"; _i="${2%/}"
    case "$_s" in /*) ;; *) echo "not absolute"; return ;; esac
    [ "${_s##*/}" = helix-lab ] || { echo "not named helix-lab"; return; }
    [ "$_s" != "$_i" ] || { echo "the install"; return; }
    case "$_i/" in "$_s/"*) echo "contains the install"; return ;; esac
    case "$_s/" in "$_i/"*) echo "inside the install"; return ;; esac
}

# Is exe $1 the binary under dir $2 (as the app sees it)?
exe_in() {
    case "$1" in
        "$(hp "$2")"/bin/helix-screen*|"$2"/bin/helix-screen*) return 0 ;;
        */bin/helix-screen*) ;;
        *) return 1 ;;
    esac
    # One dir can have two paths: the Forge-X chroot mounts it at /opt/config and /data/config.
    # shellcheck disable=SC3013  # in dash, BusyBox ash and bash
    [ "${1%/bin/helix-screen*}" -ef "$(hp "$2")" ]
}

# Could file $1, a /proc cmdline, hold word $2? Builtins only, so a scan of every process
# forks for none but the matches. read drops the NULs, so the answer can only be generous.
may_name() {
    while read -r _ml || [ -n "$_ml" ]; do
        case "$_ml" in *"$2"*) return 0 ;; esac
    done 2>/dev/null < "$1"
    return 1
}

# Pids of live helix-screen processes (never a ctl client) running from dir $1.
pids_in() {
    for d in "$HELIX_PROC_ROOT"/[0-9]*; do
        may_name "$d/cmdline" helix-screen || continue
        a0=$(tr '\000' '\n' < "$d/cmdline" 2>/dev/null | awk 'NR == 1 { print; exit }')
        case "$a0" in */helix-screen|helix-screen) ;; *) continue ;; esac
        a1=$(tr '\000' '\n' < "$d/cmdline" 2>/dev/null | awk 'NR == 2 { print; exit }')
        [ "$a1" = ctl ] && continue
        exe_in "$(app_exe "$d")" "$1" && echo "${d##*/}"
    done
}

# Every process of the stage: its app, and any process naming a path in the stage dir (the
# launcher, a ctl client). The runner's own verbs name the stage too and are left alone.
stage_pids() { # <stage>
    pids_in "$1"
    _n="$(ap "$1")/"
    for d in /proc/[0-9]*; do
        may_name "$d/cmdline" helix-lab/ || continue
        _c=$(tr '\000' ' ' < "$d/cmdline" 2>/dev/null) || continue
        case "$_c" in *"sh -s --"*) continue ;; *"$_n"*) echo "${d##*/}" ;; esac
    done
}

# Does process $2, as seen under proc dir $1, carry $3 in its command line? A recorded pid is
# killed only when it does, so a pid reused since is left alone.
cmdline_has() { # <proc root> <pid> <needle>
    [ -n "$2" ] || return 1
    tr '\000' ' ' < "$1/$2/cmdline" 2>/dev/null | grep -q -F -- "$3"
}

# The start time of process $1 in clock ticks since boot (field 22 of its stat, counted after
# the last ")" since the name may hold spaces): with the pid, it names one process, never a
# later one that reused the pid.
start_ticks() {
    sed 's/.*) //' "/proc/$1/stat" 2>/dev/null | awk '{ print $20 }'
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

# The environment of a staged app: <data root> <writable dir>, as the app sees them. A service
# restarts it, so the app never runs the startup relink into printer_data.
stage_env() {
    echo "HELIX_CACHE_DIR=$2/cache HOME=$2/home HELIX_TMP_DIR=$2/tmp HELIX_DATA_DIR=$1" \
        "HELIX_SERVICE_RESTARTS=1 HELIX_DISABLE_AUTO_UPDATES=1 HELIX_NO_SPLASH=1 HELIX_DIAGNOSTIC_UPLOADS=0"
}

in_root() { # <path as the app sees it> [args]
    _c="$1"; shift
    if [ -n "$CHROOT" ]; then chroot "$R$CHROOT" "$_c" "$@"; else "$R$_c" "$@"; fi
}

# Run a service command detached from this session, so a dropped connection cannot cut it.
detached() { # <command>
    if command -v setsid >/dev/null 2>&1; then
        setsid sh -c "$1" >/dev/null 2>&1 </dev/null
    else
        sh -c "$1" >/dev/null 2>&1 </dev/null
    fi
}

# The service command running now, if any: "<base> <start epoch> <timeout>", where <base>
# names its .pid and .done files and is the job shell's $0, so the pid can be told from a
# reused one. Start and disarm refuse while it runs, and the dead-man waits for it; a record
# past its timeout and JOB_MARGIN is stale, so a job that cannot die never blocks for good.
JOB="$R/tmp/helix-lab.svcjob"
JOB_MARGIN=30
pg_alive() { kill -0 -"$1" 2>/dev/null || kill -0 "$1" 2>/dev/null; }
pg_kill() { kill -"$2" -"$1" 2>/dev/null || kill -"$2" "$1" 2>/dev/null; }
job_alive() {
    [ -f "$JOB" ] || return 1
    read -r _jb _js _jt < "$JOB" || return 1
    [ -n "$_jb" ] && [ ! -e "$_jb.done" ] && [ -s "$_jb.pid" ] || return 1
    [ "$(now)" -le $((_js + _jt + JOB_MARGIN)) ] || return 1
    _jp=$(cat "$_jb.pid")
    kill -0 "$_jp" 2>/dev/null && cmdline_has /proc "$_jp" "$_jb"
}

# A service command, detached in a session and process group of its own and bounded:
# "finished" once it returns; "timeout" when it has not within <seconds>. On a timeout a stop
# (<kill> group) has its whole process group killed, so it cannot finish late; a start
# (<kill> shell) loses only its own shell, since an init script forks the launcher into the
# group and the group kill would take the new UI down. Done is a file the job's wrapper writes
# when it returns: a zombie keeps kill -0 true under some shells.
svc_run() { # <command> <seconds> <group|shell>
    _f="$R/tmp/helix-lab.svc.$$.$(date +%s)"
    rm -f "$_f.done" "$_f.pid"
    echo "$_f $(now) $2" > "$JOB"
    _ss=""; command -v setsid >/dev/null 2>&1 && _ss=setsid
    # A subshell redirected as a whole: a function redirected in place keeps a saved copy of
    # the caller's $(...) pipe open, and the caller would wait on the job forever. The job
    # shell execs into the command's own shell, whose $0 is <base>; the trailing ":" keeps
    # that shell alive until the command returns.
    # shellcheck disable=SC2016  # the inner shell expands them
    ( $_ss sh -c 'echo $$ >"$1.pid"; exec sh -c "$2
:" "$1"' svc "$_f" "$1"; : > "$_f.done" ) >/dev/null 2>&1 </dev/null &
    _i=0
    while [ ! -e "$_f.done" ]; do
        if [ "$_i" -ge "$2" ]; then
            _pg=$(cat "$_f.pid" 2>/dev/null)
            if [ -n "$_pg" ] && [ "$3" = group ]; then
                pg_kill "$_pg" TERM; sleep 1
                pg_alive "$_pg" && pg_kill "$_pg" KILL
            elif [ -n "$_pg" ]; then
                kill -TERM "$_pg" 2>/dev/null; sleep 1
                kill -0 "$_pg" 2>/dev/null && kill -KILL "$_pg" 2>/dev/null
            fi
            echo timeout; return 0
        fi
        sleep 1; _i=$((_i + 1))
    done
    # Only this job's own record goes; a concurrent job's stays.
    [ "$(awk '{ print $1 }' "$JOB" 2>/dev/null)" = "$_f" ] && rm -f "$JOB"
    rm -f "$_f.done" "$_f.pid"
    echo finished
}

# The first app from dir $1 that is not one of the pids in $2: an app the start brought up,
# never one that ran before the stop.
fresh_pid() { # <dir> <old pids>
    for _p in $(pids_in "$1"); do
        case " $2 " in *" $_p "*) ;; *) echo "$_p"; return 0 ;; esac
    done
}

# print_stats.state from Moonraker at <url>, through curl or else wget; "noquery" when the
# board has neither.
mr_state() { # <url>
    _q="$1/printer/objects/query?print_stats=state"
    command -v curl >/dev/null 2>&1 || command -v wget >/dev/null 2>&1 || { echo noquery; return; }
    { curl -fsS --max-time 5 "$_q" 2>/dev/null || wget -q -T 5 -O - "$_q" 2>/dev/null; } |
        sed -n 's/.*"state": *"\([^"]*\)".*/\1/p'
}

kill_wait() { # <seconds> <pids>
    _w=$1; shift
    [ -n "$*" ] || return 0
    kill "$@" 2>/dev/null
    _i=0
    while [ "$_i" -lt "$_w" ]; do
        _alive=""
        for _p in "$@"; do kill -0 "$_p" 2>/dev/null && _alive=1; done
        [ -z "$_alive" ] && return 0
        sleep 1; _i=$((_i + 1))
    done
    kill -9 "$@" 2>/dev/null
}

# Start the dead-man watcher; prints its pid. Past the deadline in <stage>/.armed it kills
# every process of the stage and starts the service, unless an app already runs from the
# stage or the install. It waits instead (another <defer> seconds, at most <defer cap> in all)
# while Moonraker reads printing or paused, and while the only apps from the install are ones
# that ran before the stop (<stage>/.prestop): those are still stopping. While a service
# command still runs it waits for that. One watcher per stage: each holds the lock dir
# <stage>/.watcher.lock with "<pid> <start ticks>" in it (also in <stage>/.watcher), and one
# that does not own the lock exits.
deadman() { # <stage> <install> <tick> <start> <svc timeout> <moonraker url> <defer> <defer cap>
    _a="$(hp "$1")/.armed"
    _l="$(hp "$1")/.watcher.lock"
    ( read -r _me _rest < /proc/self/stat
      _id="$_me $(start_ticks "$_me")"
      if ! mkdir "$_l" 2>/dev/null; then
          read -r _o _ot < "$_l/pid" 2>/dev/null
          if [ -n "${_o:-}" ] && [ "$(start_ticks "$_o")" = "${_ot:-}" ]; then exit 0; fi
          rm -rf "$_l"
          mkdir "$_l" 2>/dev/null || exit 0
      fi
      echo "$_id" > "$_l/pid"
      echo "$_id" > "$(hp "$1")/.watcher"
      _deferred=0
      while [ -e "$_a" ]; do
          [ "$(cat "$_l/pid" 2>/dev/null)" = "$_id" ] || exit 0
          _dl=$(cat "$_a" 2>/dev/null)
          if [ -n "$_dl" ] && [ "$(now)" -ge "$_dl" ]; then
              if [ "$_deferred" -lt "$8" ]; then
                  case "$(mr_state "$6")" in
                      printing|paused)
                          echo $(( $(now) + $7 )) > "$_a"; _deferred=$((_deferred + $7)); continue ;;
                  esac
                  if [ -n "$(pids_in "$2")" ] &&
                      [ -z "$(fresh_pid "$2" "$(cat "$(hp "$1")/.prestop" 2>/dev/null)")" ]; then
                      echo $(( $(now) + $7 )) > "$_a"; _deferred=$((_deferred + $7)); continue
                  fi
              fi
              if job_alive; then sleep "$3"; continue; fi
              rm -f "$_a" "$(hp "$1")/perf.go"
              # shellcheck disable=SC2046  # one word per pid
              kill_wait 10 $(stage_pids "$1" | sort -u)
              [ -n "$(pids_in "$1")$(pids_in "$2")" ] || svc_run "$4" "$5" shell >/dev/null
              rm -f "$R/tmp/helix-lab.drmhold"
              break
          fi
          sleep "$3"
      done
      [ "$(cat "$_l/pid" 2>/dev/null)" = "$_id" ] && rm -rf "$_l"
    ) >/dev/null 2>&1 </dev/null &
    echo "$!"
}

# The real file behind each link in the install's config dir (settings.json and the other
# user files, linked into printer_data): "C <path as the app sees it> <checksum>". The staged
# app must never write one of them.
config_targets() { # <install>
    _sum=$(pick_sum)
    for _e in "$(hp "$1")/config"/* "$(hp "$1")/config"/.[!.]*; do
        [ -L "$_e" ] || continue
        _t=$(readlink "$_e")
        case "$_t" in /*) _p=$_t ;; *) _p="$1/config/$_t" ;; esac
        _r=$(deref "$_e")
        [ -f "$_r" ] && echo "C $_p $($_sum < "$_r" | awk '{ print $1 }')"
    done
}

# Every directory the app may keep state in outside its install, as the app sees them: each
# board's state root (helix_cache_dir.cpp#board_state_roots, the AD5M's legacy one too), the
# StateDirectory, the $HOME fallback, and the directories holding the config link targets.
# One line per entry, "S <path> <type> [checksum|link target]", cache/ and logs/ left out,
# "S <dir> absent" for a missing one, and whether the safe-mode flag exists.
state_dirs() { # <install>
    printf '%s\n' /data/.helixscreen /data/helixscreen /user-resource/helixscreen-state \
        /mnt/UDISK/helixscreen-state /usr/data/helixscreen-state \
        /opt/config/mod_data/helixscreen-state /srv/helixscreen-state \
        /userdata/helixscreen-state /var/lib/helixscreen "${HOME:-/root}/.helixscreen"
    config_targets "$1" | awk '{ print $2 }' | sed 's#/[^/]*$##'
    for _e in "$(hp "$1")/config"/* "$(hp "$1")/config"/.[!.]*; do
        [ -L "$_e" ] && [ -d "$(deref "$_e")" ] || continue
        _t=$(readlink "$_e")
        case "$_t" in /*) echo "$_t" ;; *) echo "$1/config/$_t" ;; esac
    done
}
state_listing() { # <install>
    _sum=$(pick_sum)
    for _d in $(state_dirs "$1" | sort -u); do
        _h=$(hp "$_d")
        [ -e "$_h" ] || { echo "S $_d absent"; continue; }
        # "$_h/" so a root that is itself a link is walked, not just named.
        find "$_h/" 2>/dev/null | sed 's#//*$##; s#//#/#g' | sort | while IFS= read -r p; do
            case "$p" in "$_h"/cache|"$_h"/cache/*|"$_h"/logs|"$_h"/logs/*) continue ;; esac
            _rel="$_d${p#"$_h"}"
            if [ -L "$p" ]; then echo "S $_rel l $(readlink "$p")"
            elif [ -f "$p" ]; then echo "S $_rel f $($_sum < "$p" | awk '{ print $1 }')"
            elif [ -d "$p" ]; then echo "S $_rel d"
            else echo "S $_rel o"
            fi
        done
    done
    if [ -e "$(hp /tmp/helix-screen-safe-mode.flag)" ]; then echo "S /tmp/helix-screen-safe-mode.flag present"
    else echo "S /tmp/helix-screen-safe-mode.flag absent"; fi
}

case "$verb" in
inventory) # <install>
    a=$(app_proc) || a=""
    [ -n "$a" ] || { echo "APP none"; exit 0; }
    echo "APP ${a##*/} $(app_exe "$a")"
    echo "VERSION $(in_root "$1/bin/helix-screen" --version 2>/dev/null | awk 'NR == 1')"
    ;;
manifest) # <install> <backup files>: the install's manifest, the config link targets' sums
    # and the config backups' sums
    manifest "$(hp "$1")" | sed 's/^/M /'
    config_targets "$1"
    state_listing "$1"
    _sum=$(pick_sum)
    for f in $2; do
        if [ -f "$(hp "$f")" ]; then echo "B $f $($_sum < "$(hp "$f")" | awk '{ print $1 }')"
        else echo "B $f absent"; fi
    done
    ;;
targets) # <install>: the config link targets' sums alone, cheap enough to ask during a run
    config_targets "$1"
    ;;
config) # <install> <file>: one live config file, dereferenced
    _f=$(deref "$(hp "$1")/config/$2")
    [ -f "$_f" ] && cat "$_f"
    ;;
space) # <stage>: KB free on the stage's filesystem
    _d=$(hp "$1"); _d=${_d%/*}
    df -kP "${_d:-/}" 2>/dev/null | awk 'NR == 2 { print $4 }'
    ;;
prepare) # <stage> <install> <files> <dirs> <needs the service API: 0|1>
    _bad=$(stage_bad "$1" "$2"); [ -z "$_bad" ] || { echo "PREPARE stage $1 is $_bad"; exit 0; }
    HS=$(hp "$1"); HI=$(hp "$2")
    [ -x "$HS/bin/helix-screen" ] && [ -f "$HS/bin/helix-launcher.sh" ] || { echo "PREPARE no payload in $1"; exit 0; }
    # Every place the app looks for the plugin's install.sh from its own binary: one found
    # there would relink Moonraker's plugin at the stage.
    for _m in "$HS/moonraker-plugin" "$HS/bin/moonraker-plugin" "${HS%/*}/moonraker-plugin" \
              "$HS/share/helix/moonraker-plugin" "$R$CHROOT/usr/share/helix/moonraker-plugin"; do
        [ -e "$_m/install.sh" ] && { echo "PREPARE refused: $_m/install.sh would relink Moonraker's plugin"; exit 0; }
    done
    # A service command is bounded by killing its session's process group; without setsid it
    # has none of its own.
    setsid true >/dev/null 2>&1 || { echo "PREPARE skip: the board has no setsid to bound service commands with"; exit 0; }
    if [ "$5" = 1 ] && ! curl --version >/dev/null 2>&1 && ! wget --help 2>&1 | grep -q post-data; then
        echo "PREPARE refused: no curl, and no wget with --post-data, to reach Moonraker's service API"
        exit 0
    fi
    # The app runs <install>/config/restore-user-config.sh at startup when no service
    # restarts it; on the stage that would replace the copies below with links into the real
    # printer_data. The launch also says a service restarts it, so neither runs.
    rm -f "$HS/bin/helix-watchdog" "$HS/config/restore-user-config.sh"; rm -rf "$HS/platform"
    mkdir -p "$HS/config" "$HS/shots" "$HS/cache" "$HS/home" "$HS/tmp" || { echo "PREPARE cannot write $1"; exit 0; }
    # A copy written through a link would land in the real file it points at.
    [ -L "$HS/config" ] && { echo "PREPARE refused: $1/config is a link"; exit 0; }
    for f in $3; do
        [ -L "$HS/config/$f" ] && { echo "PREPARE refused: $1/config/$f is a link"; exit 0; }
    done
    for d in $4; do
        [ -L "$HS/config/$d" ] && { echo "PREPARE refused: $1/config/$d is a link"; exit 0; }
        [ -d "$HS/config/$d" ] && [ -n "$(find "$HS/config/$d" -type l 2>/dev/null)" ] &&
            { echo "PREPARE refused: $1/config/$d holds a link"; exit 0; }
    done
    for f in $3; do
        _s=$(deref "$HI/config/$f")
        [ -f "$_s" ] && { cat "$_s" > "$HS/config/$f" || { echo "PREPARE cannot copy $f"; exit 0; }; }
    done
    for d in $4; do
        _s=$(deref "$HI/config/$d")
        [ -d "$_s" ] && { mkdir -p "$HS/config/$d" && cp -R "$_s/." "$HS/config/$d/"; }
    done
    [ -s "$HS/config/settings.json" ] || { echo "PREPARE no settings.json to copy from the install"; exit 0; }
    # A tool-map restore an earlier session owes is replayed at connect as live G-code; the
    # staged app owes nothing.
    echo '{}' > "$HS/config/pending_remap.json"
    [ -L "$HS/config/settings.json" ] && { echo "PREPARE refused: $1/config/settings.json is a link"; exit 0; }
    _env="$HS/config/helixscreen.env"
    [ -f "$_env" ] || : > "$_env"
    grep -v -e '^HELIX_REMOTE_CONTROL=' -e '^HELIX_REMOTE_SOCKET=' -e '^HELIX_DISABLE_AUTO_UPDATES=' \
        -e '^HELIX_NO_SPLASH=' -e '^HELIX_DIAGNOSTIC_UPLOADS=' "$_env" > "$_env.new"
    { echo "HELIX_REMOTE_CONTROL=1"; echo "HELIX_REMOTE_SOCKET=$SOCK"
      echo "HELIX_DISABLE_AUTO_UPDATES=1"; echo "HELIX_NO_SPLASH=1"
      echo "HELIX_DIAGNOSTIC_UPLOADS=0"; } >> "$_env.new"
    mv "$_env.new" "$_env" && echo "PREPARE ok"
    ;;
catfile) # <path as the app sees it>
    cat "$(hp "$1")" 2>/dev/null
    ;;
taillog) # <path as the app sees it> <bytes>: the end of a log, nothing when there is none
    _f=$(hp "$1")
    [ -f "$_f" ] || exit 0
    tail -c "$2" "$_f" 2>/dev/null || tail -n 20000 "$_f"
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
    rm -f "$R/tmp/helix-lab.drmhold"
    cmdline_has /proc "$4" drmhold && kill "$4" 2>/dev/null
    if [ -n "$_held" ]; then echo "DRM held-by-app"; else echo "DRM not-held"; fi
    ;;
stoparm) # <stage> <install> <seconds> <tick> <stop> <start> <svc timeout> <url> <defer> <cap>
    # The dead-man timer first, then the stop: no moment exists with the service stopped and
    # nothing to start it again.
    _a="$(hp "$1")/.armed"
    [ -e "$_a" ] && { echo "ARMED exists"; exit 0; }
    echo $(( $(now) + $3 )) > "$_a" || { echo "ARMED failed"; exit 0; }
    echo "ARMED $(deadman "$1" "$2" "$4" "$6" "$7" "$8" "$9" "${10}")"
    # The apps that ran before the stop, kept in the stage for every start that follows (the
    # runner's, its EXIT trap's, the dead-man's): one is verified only by an app not among them.
    pids_in "$2" | tr '\n' ' ' > "$(hp "$1")/.prestop"
    echo "PRESTOP $(cat "$(hp "$1")/.prestop")"
    [ "$(svc_run "$5" "$7" group)" = finished ] || { echo "STOPPED timeout"; exit 0; }
    _i=0
    while [ "$_i" -lt 15 ]; do
        app_proc >/dev/null || { echo "STOPPED ok"; exit 0; }
        sleep 1; _i=$((_i + 1))
    done
    # The stop returned and nothing is stopping the app any more: it is the UI, not an app
    # on its way out.
    rm -f "$(hp "$1")/.prestop"
    echo "STOPPED still-running"
    ;;
launch) # <stage> <drm or ""> <seconds>: start the staged launcher, report the staged app's pid
    _sa=$(ap "$1")
    # Every writable path inside the stage: config, data root and cwd, temp files.
    _env="$(stage_env "$_sa" "$_sa") HELIX_CONFIG_DIR=$_sa/config HELIX_LOG_DEST=file HELIX_LOG_FILE=$_sa/lab.log"
    [ -n "${2:-}" ] && _env="$_env HELIX_DRM_DEVICE=$2"
    _ss=""; command -v setsid >/dev/null 2>&1 && _ss=setsid
    if [ -n "$CHROOT" ]; then
        # shellcheck disable=SC2086
        $_ss chroot "$R$CHROOT" sh -c "cd $(shquote "$1") && exec env $_env $(shquote "$1/bin/helix-launcher.sh")" \
            >"$(hp "$1")/launcher.log" 2>&1 </dev/null &
    else
        # shellcheck disable=SC2086
        ( cd "$R$1" && exec $_ss env $_env "$R$1/bin/helix-launcher.sh" ) >"$(hp "$1")/launcher.log" 2>&1 </dev/null &
    fi
    echo "LAUNCHER $!"
    _i=0
    while [ "$_i" -lt "${3:-30}" ]; do
        _p=$(pids_in "$1" | awk 'NR == 1')
        [ -n "$_p" ] && { echo "APP $_p"; exit 0; }
        sleep 1; _i=$((_i + 1))
    done
    echo "APP none"
    ;;
perf) # <stage> <flags> <settle> <window> <samples> <tour pause> <moonraker url> <drm or ""> <print floor KB>
    BIN="$(ap "$1")/bin/helix-screen"; FLAGS=$2; SETTLE=$3; WINDOW=$4; SAMPLES=$5; TOUR_PAUSE=$6
    PERF_URL=$7; IDLE_ONLY=false; HROOT=""; MIN_PRINT_KB=$9
    [ -z "$CHROOT" ] || HROOT="$R$CHROOT"
    WORK="$(ap "$1")/perf"; SETTINGS="$(ap "$1")/config/settings.json"; SOCK=$PERF_SOCK
    PERF_ENV="$(stage_env "$(ap "$1")" "$WORK") HELIX_REMOTE_CONTROL=1${8:+ HELIX_DRM_DEVICE=$8}"
    # killstage removes this, so a measurement that outlived its ssh call starts nothing more.
    GCODE="$(ap "$1")/assets/test_gcodes/3DBenchy.gcode"
    GO="$(hp "$1")/perf.go"; : > "$GO"
    perf_gate() {
        case "$(mr_state "$PERF_URL")" in
            standby|complete|cancelled|error) return 0 ;;
        esac
        say "SKIPPED the printer went busy"; perf_cleanup; exit 0
    }
    perf_init
    cd "$(hp "$1")" || exit 0
    perf_phases
    perf_kill
    ;;
drain) # <install> <seconds>: wait for the install's app to exit (a stop that outlived its client)
    _i=0
    while [ -n "$(pids_in "$1")" ]; do
        [ "$_i" -ge "$2" ] && { echo "DRAINED timeout"; exit 0; }
        sleep 1; _i=$((_i + 1))
    done
    echo "DRAINED ok"
    ;;
kick) # <stage> <seconds> <install> <tick> <start> <svc timeout> <url> <defer> <cap>
    # Move the deadline; KICKED <watcher pid> only while it is armed. The watcher is the one
    # the device recorded; when it is gone, a fresh one is started.
    _a="$(hp "$1")/.armed"
    [ -e "$_a" ] || { echo "KICK missing"; exit 0; }
    echo $(( $(now) + $2 )) > "$_a" || { echo "KICK failed"; exit 0; }
    _w=""; _wt=""
    read -r _w _wt < "$(hp "$1")/.watcher" 2>/dev/null
    if [ -n "$_w" ] && [ "$(start_ticks "$_w")" = "$_wt" ] &&
        [ "$(cat "$(hp "$1")/.watcher.lock/pid" 2>/dev/null)" = "$_w $_wt" ]; then
        echo "KICKED $_w"
    else
        echo "KICKED $(deadman "$1" "$3" "$4" "$5" "$6" "$7" "$8" "$9")"
    fi
    ;;
disarm) # <stage>
    job_alive && { echo "DISARM busy"; exit 0; }
    rm -f "$(hp "$1")/.armed"
    _w=""; _wt=""
    read -r _w _wt < "$(hp "$1")/.watcher" 2>/dev/null
    [ -n "$_w" ] && [ "$(start_ticks "$_w")" = "$_wt" ] && kill "$_w" 2>/dev/null
    rm -rf "$(hp "$1")/.watcher.lock" "$(hp "$1")/.watcher"
    echo "DISARMED"
    ;;
killstage) # <stage> <launcher pid> <seconds>
    rm -f "$(hp "$1")/perf.go" "$R$CHROOT$PERF_SOCK"
    _l=""; cmdline_has "$HELIX_PROC_ROOT" "${2:-}" "$(ap "$1")/" && _l=$2
    # shellcheck disable=SC2046  # one word per pid
    kill_wait "$3" $(stage_pids "$1" | sort -u) $_l
    if [ -n "$(pids_in "$1")" ]; then echo "KILLED still-running"; else echo "KILLED ok"; fi
    ;;
start) # <command> <install> <stable seconds> <wait seconds> <svc timeout> <stage>
    # Start the service; an app not among the ones still stopping (<stage>/.prestop) must run
    # from the install, and still run after <stable>. A start that times out loses only its
    # shell: the app it launched may still come up, and counts.
    _old=$(cat "$(hp "${6:-}")/.prestop" 2>/dev/null)
    job_alive && { echo "START busy: a service command is still running"; exit 0; }
    [ -n "$(pids_in "$2")" ] || svc_run "$1" "$5" shell >/dev/null
    _i=0; _p=""
    while [ "$_i" -lt "$4" ]; do
        _p=$(fresh_pid "$2" "$_old")
        [ -n "$_p" ] && break
        sleep 1; _i=$((_i + 1))
    done
    [ -n "$_p" ] || { echo "START none"; exit 0; }
    sleep "$3"
    # A watchdog may have restarted it meanwhile: any new app from the install counts.
    _p=$(fresh_pid "$2" "$_old")
    if [ -n "$_p" ]; then echo "START $_p"; else echo "START died"; fi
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
rmstage) # <stage> <install>
    _bad=$(stage_bad "$1" "$2"); [ -z "$_bad" ] || { echo "RMSTAGE refused: $1 is $_bad"; exit 0; }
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
    D_MIN_PRINT_KB=$LAB_PERF_MIN_PRINT_KB
    [ "$(lf_lab "$1" mock_print)" != true ] || D_MIN_PRINT_KB=""
    D_CAMERA_FORBIDDEN=$(jq -r ".devices[$1].lab.camera_forbidden // false" "$BUDGETS")
    farm_device_ssh "$BUDGETS" "$1"
    farm_ssh_opts "$LAB_SSH_OPTS"
    # A hung connection is noticed in a minute rather than at TCP's own timeout.
    FARM_SSH_OPTS+=(-o ServerAliveInterval=15 -o ServerAliveCountMax=4)
    # One multiplexed connection per device: the walk makes hundreds of short calls.
    [ -z "${LAB_MUX_DIR:-}" ] ||
        FARM_SSH_OPTS+=(-o ControlMaster=auto -o "ControlPath=$LAB_MUX_DIR/%C" -o ControlPersist=120)
}

# Run a command, in a session of its own while a restore runs (LF_DETACH), so a Ctrl-C to
# the terminal's process group does not cut it.
lf_run() {
    if [ "${LF_DETACH:-0}" = 1 ] && command -v setsid >/dev/null 2>&1; then
        setsid -w "$@"
    else
        "$@"
    fi
}

# Run a command string on the device. farm_sshpass puts FARM_PREFIX in front of sshpass.
lf_ssh() {
    local FARM_PREFIX=()
    if [ "${LF_DETACH:-0}" = 1 ] && command -v setsid >/dev/null 2>&1; then FARM_PREFIX=(setsid -w); fi
    if [ "${FARM_SSH[0]}" = farm_sshpass ]; then
        "${FARM_SSH[@]}" "${FARM_SSH_OPTS[@]}" "$D_HOST" "$@"
    else
        ${FARM_PREFIX[@]+"${FARM_PREFIX[@]}"} "${FARM_SSH[@]}" "${FARM_SSH_OPTS[@]}" "$D_HOST" "$@"
    fi
}

# lf_remote <verb> [args]: one printer-side verb; its stdout is the answer.
lf_remote() {
    local cmd="sh -s --" a
    for a in "$@"; do cmd+=" $(shquote "$a")"; done
    { printf 'R=%s\nCHROOT=%s\nSOCK=%s\nCLOCK=%s\n' "$(shquote "$LAB_DEVICE_ROOT")" "$(shquote "$D_CHROOT")" \
          "$(shquote "$LAB_SOCK")" "$(shquote "$LAB_CLOCK")"
      cat "$HERE/lib/printer_side.sh"
      printf '%s\n' "$PERF_REMOTE"
      printf '%s\n' "$LAB_REMOTE"; } | lf_ssh "$cmd" 2>/dev/null
}

# Move the dead-man's deadline <seconds> out; 1 when it did not answer that it is armed.
# The Moonraker the dead-man asks about prints: the device's own at 127.0.0.1, unless the
# row's Moonraker is on another host than the ssh one.
lf_watch_url() {
    local mr_host ssh_host=${D_HOST#*@}
    mr_host=$(lf_mr_host)
    case "$mr_host" in
        "$ssh_host"|127.0.0.1|localhost|"[::1]") printf 'http://127.0.0.1:%s' "$(lf_mr_port)" ;;
        *) printf '%s' "$D_MR" ;;
    esac
}

# The dead-man's own arguments, for the call that arms it and every kick that may re-arm it.
lf_deadman_args() {
    DM_ARGS=("$D_INSTALL" "$LAB_DEADMAN_TICK" "$(lf_start_cmd)" "$LAB_SVC_TIMEOUT" "$(lf_watch_url)"
        "$LAB_DEADMAN_DEFER" "$LAB_DEADMAN_DEFER_CAP")
}

# Move the dead-man's deadline <seconds> out, up to three tries; a watcher that died is
# replaced on the device. 1 when the device never answered KICKED, or answered that
# the timer is no longer armed.
lf_kick() {
    local out try
    lf_deadman_args
    for try in 1 2 3; do
        out=$(lf_remote kick "$D_STAGE" "$1" "${DM_ARGS[@]}")
        case "$out" in
            "KICKED "[0-9]*) return 0 ;;
            "KICK missing") return 1 ;;
        esac
        [ "$try" = 3 ] || sleep "$try"
    done
    return 1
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

# print_stats.state from the device's Moonraker, empty when unreadable.
lf_print_state() {
    lf_run curl -fsS --max-time 5 "$D_MR/printer/objects/query?print_stats=state" 2>/dev/null |
        sed -n 's/.*"state": *"\([^"]*\)".*/\1/p'
}
lf_idle() {
    D_STATE=$(lf_print_state)
    lab_in_list "$D_STATE" "$LAB_IDLE_STATES"
}

# The host and port of the row's Moonraker URL; with no port, the scheme's (80, or 443 for https).
lf_mr_host() {
    local hp=${D_MR#*://}
    hp=${hp%%/*}
    case "$hp" in \[*) printf '%s' "${hp%%]*}]" ;; *) printf '%s' "${hp%%:*}" ;; esac
}
lf_mr_port() {
    local hp=${D_MR#*://} host
    hp=${hp%%/*}
    host=$(lf_mr_host)
    case "${hp#"$host"}" in
        :*[!0-9]*|:) printf 80 ;;
        :*) printf '%s' "${hp#"$host":}" ;;
        *) case "$D_MR" in https://*) printf 443 ;; *) printf 80 ;; esac ;;
    esac
}

# The FlashForge PA-sweep driver latches that read set (output_pin enable_pin_tmc_x/_y not 0),
# one per line; 1 when Moonraker cannot be asked. The dev build's pa_run_recovery answers a
# set latch with live G-code the installed release never sends, so such a board is skipped.
# A board without those pins lists nothing.
lf_pa_latched() {
    local body
    body=$(lf_run curl -fsS --max-time 5 \
        "$D_MR/printer/objects/query?output_pin%20enable_pin_tmc_x&output_pin%20enable_pin_tmc_y" 2>/dev/null) ||
        return 1
    jq -r '.result.status // {} | to_entries[]
           | select(.key | startswith("output_pin enable_pin_tmc_"))
           | select((.value.value // 0) != 0) | .key' <<<"$body" 2>/dev/null
}

# lf_pa_skip_reason: why the PA latch check skips this device, or nothing.
lf_pa_skip_reason() {
    local pins
    if ! pins=$(lf_pa_latched); then
        echo "could not read the PA-sweep driver latches"
    elif [ -n "$pins" ]; then
        echo "PA-sweep driver latch set ($(tr '\n' ',' <<<"$pins" | sed 's/,$//')): the staged app would send its recovery G-code"
    fi
}

# A Moonraker URL with a loopback host names the device itself: ask it at the ssh host.
lf_unloop() { # <url>
    local host=${D_HOST#*@} rest=${1#*://} h
    case "$rest" in
        \[*) h="${rest%%]*}]" ;;
        *) h=${rest%%[:/]*} ;;
    esac
    case "$h" in
        127.0.0.1|localhost|"[::1]") printf 'http://%s%s' "$host" "${rest#"$h"}" ;;
        *) printf '%s' "$1" ;;
    esac
}

# The service API commands for stop_via moonraker-service, run on the device, so the dead-man
# timer can start the service with no runner. wget stands in where a board has no curl.
lf_service_api() { # <stop|start>
    local url
    url="http://127.0.0.1:$(lf_mr_port)/machine/services/$1?service=helixscreen"
    printf 'curl -fsS --max-time 30 -X POST %s >/dev/null 2>&1 || wget -q -T 30 -O /dev/null --post-data= %s' \
        "$(shquote "$url")" "$(shquote "$url")"
}

# The commands that stop and start the service, as device shell commands.
lf_stop_cmd() {
    case "$D_STOP_VIA" in
        deploy-stop-app) cat "$LAB_DEPLOY_STOP_SCRIPT" ;;
        moonraker-service) lf_service_api stop ;;
        *) printf '%s' "$D_STOP" ;;
    esac
}
lf_start_cmd() {
    case "$D_STOP_VIA" in
        moonraker-service) lf_service_api start ;;
        *) printf '%s' "$D_START" ;;
    esac
}

# --- the Moonraker database ---------------------------------------------------------------

# lf_db_item <item> <out file>: a namespace as one JSON object, {} when Moonraker answers 404;
# a namespace:key item as {"value": V}, {} when the key is absent. 1 for any other answer:
# unreadable is never "absent".
lf_db_item() {
    local ns=${1%%:*} key="" code tmp
    [ "$ns" = "$1" ] || key=${1#*:}
    if [ "$1" = webcams ]; then lf_webcam_list "$2"; return; fi
    tmp=$(mktemp) || return 1
    code=$(lf_run curl -sS --max-time 10 -o "$tmp" -w '%{http_code}' --get --data-urlencode "namespace=$ns" \
        ${key:+--data-urlencode "key=$key"} "$D_MR/server/database/item" 2>/dev/null) || code=""
    case "$code" in
        200) if [ -n "$key" ]; then jq -S '{value: .result.value}' "$tmp"
             else jq -S '.result.value // {}' "$tmp"; fi >"$2" 2>/dev/null || code="" ;;
        404) echo '{}' >"$2" ;;
    esac
    rm -f "$tmp"
    [ "$code" = 200 ] || [ "$code" = 404 ]
}

# Moonraker's webcams, read through its webcam API, the only way its live list changes:
# {"<uid>": {fields}} for each webcam not sourced from moonraker.conf; {} when Moonraker has
# no webcam API (404). 1 when unreadable.
lf_webcam_list() { # <out file>
    local code tmp
    tmp=$(mktemp) || return 1
    code=$(lf_run curl -sS --max-time 10 -o "$tmp" -w '%{http_code}' "$D_MR/server/webcams/list" 2>/dev/null) ||
        code=""
    case "$code" in
        200) jq -S '[.result.webcams // [] | .[] | select(.source != "config")]
                    | map({(.uid): del(.uid)}) | add // {}' "$tmp" >"$1" 2>/dev/null || code="" ;;
        404) echo '{}' >"$1" ;;
    esac
    rm -f "$tmp"
    [ "$code" = 200 ] || [ "$code" = 404 ]
}

# Every item into <dir>/<namespace>.json. 1 when any item is unreadable, 3 when a kick
# (with "kick", during a restore: one before each item) failed.
lf_db_dump() { # <dir> [kick]
    local item
    mkdir -p "$1"
    for item in $LAB_DB_ITEMS; do
        if [ "${2:-}" = kick ]; then lf_kick "$(lf_restore_deadline)" || return 3; fi
        lf_db_item "$item" "$1/${item%%:*}.json" || return 1
    done
}

# The changes between two dumps of one namespace, one per line: ACTION<TAB>dotted.key.
# Keys are compared one level down inside an object both sides hold, so a change to one
# sub-key never rewrites its siblings. A key whose name holds "." cannot be addressed through
# Moonraker's dotted keys: DOT, a restore failure. Given the current dump, a key that moved
# since <left> (another client wrote it) is SKIP; else POST (put back) or DELETE (the run
# added it).
LF_DB_ACTIONS='
  def has_path($p): if ($p | length) == 1 then has($p[0])
                    else ((.[$p[0]] | type) == "object") and (.[$p[0]] | has($p[1])) end;
  def at($p): if has_path($p) then [getpath($p)] else [] end;
  ($b[0]) as $b | ($l[0]) as $l | ($c[0]) as $c
  | ([$b, $l] | map(keys) | add | unique)[] as $k
  | (if (($b[$k] | type) == "object") and (($l[$k] | type) == "object")
     then ([$b[$k], $l[$k]] | map(keys) | add | unique)[] | [$k, .]
     else [$k] end) as $p
  | select(($b | at($p)) != ($l | at($p)))
  | if any($p[]; contains(".")) then "DOT\t\($p | join("."))"
    elif ($c | at($p)) != ($l | at($p)) then "SKIP\t\($p | join("."))"
    elif ($b | has_path($p)) then "POST\t\($p | join("."))"
    else "DELETE\t\($p | join("."))" end'

# Webcams act on whole webcams by uid, through the webcam API: POST puts a changed one back
# in place, READD posts one the run removed (Moonraker gives it a new uid), DELETE removes
# one the run added.
LF_WEBCAM_ACTIONS='
  ($b[0]) as $b | ($l[0]) as $l | ($c[0]) as $c
  | ([$b, $l] | map(keys) | add | unique)[] as $k
  | select($b[$k] != $l[$k])
  | if $c[$k] != $l[$k] then "SKIP\t\($k)"
    elif ($b | has($k)) and ($l | has($k)) then "POST\t\($k)"
    elif ($b | has($k)) then "READD\t\($k)"
    else "DELETE\t\($k)" end'

# A namespace:key item acts on exactly that key: one line, or none when it did not change.
LF_DB_KEY_ACTION='
  ($b[0]) as $b | ($l[0]) as $l | ($c[0]) as $c
  | if $b == $l then empty
    elif $c != $l then "SKIP\t\($k)"
    elif ($b | has("value")) then "POST\t\($k)"
    else "DELETE\t\($k)" end'

# Put back what the staged app changed: <before> is the dump after the stop, <left> the one
# after the staged app died. A dead-man kick precedes each item and each write. Then each item
# written to is read once and every key put back must match <before>.
# 0 done, 1 Moonraker refused a read or write, 2 a key differs after, 3 a kick failed,
# 4 a changed key has a dot in its name and could not be put back, 5 a webcam the run removed
# is back only under a new uid ("REUID webcams <old> <new>" lines in <log>).
lf_db_restore() { # <before dir> <left dir> <log>
    local item ns key b l c act k written="" dots=0 reuid=0
    for item in $LAB_DB_ITEMS; do
        ns=${item%%:*}; key=""; [ "$ns" = "$item" ] || key=${item#*:}
        b="$1/$ns.json"; l="$2/$ns.json"; c="$2/$ns.current.json"
        cmp -s "$b" "$l" && continue
        lf_kick "$(lf_restore_deadline)" || return 3
        lf_db_item "$item" "$c" || return 1
        while IFS=$'\t' read -r act k; do
            [ -n "$k" ] || continue
            echo "$act $ns $k" >>"$3"
            if [ "$item" = webcams ]; then
                lf_kick "$(lf_restore_deadline)" || return 3
                case "$act" in
                    POST|READD)
                        jq -c --arg k "$k" --arg act "$act" \
                            '.[$k] + (if $act == "POST" then {uid: $k} else {} end)' "$b" |
                            lf_run curl -fsS --max-time 10 -X POST -H 'Content-Type: application/json' \
                                --data @- "$D_MR/server/webcams/item" >/dev/null 2>&1 || return 1 ;;
                    DELETE)
                        lf_run curl -fsS --max-time 10 -X DELETE --get --data-urlencode "uid=$k" \
                            "$D_MR/server/webcams/item" >/dev/null 2>&1 || return 1 ;;
                esac
                case "$act" in POST|READD|DELETE) written+="$item"$'\n' ;; esac
                continue
            fi
            case "$act" in
                POST)
                    lf_kick "$(lf_restore_deadline)" || return 3
                    if [ -n "$key" ]; then
                        jq -c --arg ns "$ns" --arg k "$k" '{namespace: $ns, key: $k, value: .value}' "$b"
                    else
                        jq -c --arg ns "$ns" --arg k "$k" '{namespace: $ns, key: $k, value: getpath($k | split("."))}' "$b"
                    fi | lf_run curl -fsS --max-time 10 -X POST -H 'Content-Type: application/json' --data @- \
                        "$D_MR/server/database/item" >/dev/null 2>&1 || return 1 ;;
                DELETE)
                    lf_kick "$(lf_restore_deadline)" || return 3
                    lf_run curl -fsS --max-time 10 -X DELETE --get --data-urlencode "namespace=$ns" \
                        --data-urlencode "key=$k" "$D_MR/server/database/item" >/dev/null 2>&1 || return 1 ;;
                DOT) dots=1 ;;
            esac
            case "$act" in POST|DELETE) written+="$item"$'\n' ;; esac
        done < <(if [ "$item" = webcams ]; then
                     jq -rn --slurpfile b "$b" --slurpfile l "$l" --slurpfile c "$c" "$LF_WEBCAM_ACTIONS"
                 elif [ -n "$key" ]; then
                     jq -rn --slurpfile b "$b" --slurpfile l "$l" --slurpfile c "$c" --arg k "$key" "$LF_DB_KEY_ACTION"
                 else
                     jq -rn --slurpfile b "$b" --slurpfile l "$l" --slurpfile c "$c" "$LF_DB_ACTIONS"
                 fi)
    done
    # The final read: one per item written to.
    while IFS= read -r item; do
        [ -n "$item" ] || continue
        ns=${item%%:*}; key=""; [ "$ns" = "$item" ] || key=${item#*:}
        lf_db_item "$item" "$2/$ns.final.json" || return 1
        if [ "$item" = webcams ]; then
            # A webcam posted again carries a new uid: compare the webcams themselves, then name
            # each uid that moved. Settings elsewhere (HelixScreen's remote-screen webcam,
            # Mainsail's per-webcam settings) refer to a webcam by its uid.
            [ "$(jq -cS '[.[]] | sort' "$1/$ns.json")" = "$(jq -cS '[.[]] | sort' "$2/$ns.final.json")" ] || return 2
            jq -rn --slurpfile b "$1/$ns.json" --slurpfile f "$2/$ns.final.json" '
                ($b[0]) as $b | ($f[0]) as $f
                | $b | keys[] as $k | select($f | has($k) | not)
                | "REUID\twebcams\t\($k)\t\([$f | to_entries[] | select(.value == $b[$k]) | .key
                                               | select(. as $u | $b | has($u) | not)] | join(","))"' |
                tr '\t' ' ' >>"$3"
            grep -q '^REUID webcams ' "$3" && reuid=1
            continue
        fi
        if [ -n "$key" ]; then
            [ "$(jq -cS . "$1/$ns.json")" = "$(jq -cS . "$2/$ns.final.json")" ] || return 2
            continue
        fi
        while IFS=$'\t' read -r act k; do
            [ "$act" = POST ] || [ "$act" = DELETE ] || continue
            jq -e -n --slurpfile b "$1/$ns.json" --slurpfile f "$2/$ns.final.json" --arg k "$k" '
                ($k | split(".")) as $p
                | def at($x): if ($p | length) == 1 then ($x | if has($p[0]) then [.[$p[0]]] else [] end)
                              else ($x | if (.[$p[0]] | type) == "object" and (.[$p[0]] | has($p[1]))
                                         then [getpath($p)] else [] end) end;
                at($b[0]) == at($f[0])' >/dev/null || return 2
        done < <(grep -E "^(POST|DELETE) $ns " "$3" | sed "s/^\([A-Z]*\) $ns /\1\t/")
    done < <(printf '%s' "$written" | awk 'NF && !seen[$0]++')
    [ "$dots" = 0 ] || return 4
    [ "$reuid" = 0 ] || return 5
}

lf_snapshot() { # <label> <out dir>
    local args=(--ssh "$D_HOST" --out "$2")
    [ -n "$D_PASS_ENV" ] && args+=(--sshpass-env "$D_PASS_ENV")
    [ -n "$D_CHROOT" ] && args+=(--chroot "$D_CHROOT")
    args+=(--install-dir "$D_CHROOT$D_INSTALL")
    args+=(--http "$(lf_mr_host)" --port "$(lf_mr_port)")
    PLUGIN_SNAP_SSH_OPTS="$LAB_SSH_OPTS -o ServerAliveInterval=15 -o ServerAliveCountMax=4" \
        "$LAB_SNAPSHOT" "${args[@]}" "$D_NAME" "$1" 2>/dev/null | tail -n 1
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
LF_SIGNAL=""     # a signal that arrived during a restore, acted on once it ends
LF_SIGNALED=""   # the run is ending because of a signal
LF_DONE=""       # the run reached its own end
LF_IN_EXIT=0     # the EXIT trap runs: signals stay ignored to the end
D_KICKER=""      # the dead-man kicker that runs during the walk
RESTORE_STATE=ok # the last restore: ok | pending | failed (lf_restore)
RESTORE_WHAT=""  # what that restore could not put back

lf_release() {
    [ "$D_CLAIMED" = 1 ] || return 0
    D_CLAIMED=0
    [ "$D_KEEP_CLAIM" = 1 ] && return 0
    "$HELIX_CLAIM" release-if-owned-by "$$" "device:$D_NAME" >/dev/null 2>&1
}

# helix-claim has no way to change a live claim's note, and `take` refuses a claim that is
# LIVE, this run's own included, so the note is changed by a release and a fresh take.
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

# lf_snapshot_install <dir>: the install manifest and the config backups' sums. Sets
# D_SNAP_SECS to how long it took. 1 when unreadable.
lf_snapshot_install() {
    local out t0
    t0=$(lf_now)
    mkdir -p "$1"
    out=$(lf_remote manifest "$D_INSTALL" "$LAB_BACKUP_FILES") || true
    D_SNAP_SECS=$(( $(lf_now) - t0 ))
    [ -n "$out" ] || return 1
    sed -n 's/^M //p' <<<"$out" >"$1/manifest.txt"
    sed -n 's/^B //p' <<<"$out" >"$1/backups.txt"
    sed -n 's/^C //p' <<<"$out" >"$1/targets.txt"
    sed -n 's/^S //p' <<<"$out" >"$1/states.txt"
}

# Copy each config backup (backups.txt) and each config link target (targets.txt) the
# snapshot in <dir> lists into <dir>/backups/<n> and <dir>/targets/<n>, and check each copy
# against the checksum the device took, with the device's algorithm (its length tells which).
# 1, naming the path, on a mismatch: a copy that is not the file must never be written back
# over it.
lf_capture_backups() { # <dir>
    local list path sum got i
    for list in backups targets; do
        mkdir -p "$1/$list"
        i=0
        while read -r path sum; do
            i=$((i + 1))
            [ "$sum" = absent ] && continue
            lf_remote catfile "$path" >"$1/$list/$i"
            case "${#sum}" in
                64) got=$(sha256sum <"$1/$list/$i" | awk '{ print $1 }') ;;
                *) got=$(md5sum <"$1/$list/$i" | awk '{ print $1 }') ;;
            esac
            [ "$got" = "$sum" ] || { echo "$path"; return 1; }
        done <"$1/$list.txt"
    done
}

# Write back each config backup or config link target that differs in <after dir> from the
# baseline, or remove a backup the run created. Prints each config link target it wrote back.
lf_restore_backups() { # <after dir>
    local list path sum i
    for list in backups targets; do
        i=0
        while read -r path sum; do
            i=$((i + 1))
            grep -qxF "$path $sum" "$1/$list.txt" && continue
            if [ "$sum" = absent ]; then
                lf_ssh "rm -f $(shquote "$(lf_hp "$path")")" >/dev/null 2>&1
            else
                lf_ssh "cat > $(shquote "$(lf_hp "$path")")" <"$D_OUT/before/$list/$i" >/dev/null 2>&1
            fi
            echo "restored $path" >>"$D_OUT/after/backups-restore.log"
            [ "$list" = targets ] && echo "$path"
        done <"$D_OUT/before/$list.txt"
    done
}

# The config link targets the staged app has changed so far, one per line; nothing when none.
# An empty answer where the baseline lists targets is a failed check, never "no change".
lf_changed_targets() {
    local now
    now=$(lf_remote targets "$D_INSTALL" | sed -n 's/^C //p')
    if [ -z "$now" ] && [ -s "$D_OUT/before/targets.txt" ]; then
        echo "(config link targets: the check got no answer)"
        return 0
    fi
    diff <(sort "$D_OUT/before/targets.txt") <(sort <<<"$now") | sed -n 's/^> \([^ ]*\) .*/\1/p'
}

# The stage's own settings.json, edited where the staged build reads it (no config migration
# touches these keys): telemetry off, so nothing goes out under the real device's identity;
# no self-update; the first-launch prompts answered, so none covers the walk or offers a
# button that writes outside the stage (the HelixPrint plugin install offer declined, the
# tour and its what's-new pages seen, the screensaver notice, the rollback notice and the
# upgrade banner off); and, for every printer, the startup actions that would send G-code or
# a Moonraker write with no one asking: the one-shot firmware z-offset persistence command
# recorded as already sent, an owed timelapse-mode restore dropped, the LED power-on and
# auto-state switched off, a runout recovery owed to the other head dropped, and the offer
# of a hardware setup deferred at the wizard settled. Written back over the copy and read
# again; 1 on any failure, with the reason on stdout.
LF_STAGE_SETTINGS_EDIT='
  def obj(k): if (.[k] | type) == "object" or .[k] == null then . else error("\(k) is not an object") end;
  .telemetry_enabled = false
  | .update.auto_mode = 0
  | .update.rollback_notice = ""
  | .plugin_install_declined = true
  | obj("tour") | .tour.completed = true
  | .tour.last_seen_version = ([.tour.last_seen_version // 0, 1000000] | max)
  | obj("display") | .display.screensaver_migration_notice_pending = false
  | obj("upgrade_nudge") | .upgrade_nudge.intensity = "off"
  | if (.printers | type) == "object" then .printers |= with_entries(
      # .printers also holds plain settings beside the printer entries (show_printer_switcher).
      if (.value | type) != "object" then . else .value |= (
        .zoffset_persistence_enable_sent = true
        | .hardware_setup_deferred = false
        | if (.runout_other_head | type) == "object" then del(.runout_other_head.pending_restore) else . end
        | if (.timelapse | type) == "object" then del(.timelapse.pending_mode_restore) else . end
        | if (.leds | type) == "object" then .leds.led_on_at_start = false
            | if (.leds.auto_state | type) == "object" then .leds.auto_state.enabled = false else . end
          else . end) end)
    else . end'
lf_stage_settings() {
    local src="$D_OUT/stage-settings.orig.json" new="$D_OUT/stage-settings.json" err
    lf_remote catfile "$D_STAGE/config/settings.json" >"$src"
    if ! err=$(jq "$LF_STAGE_SETTINGS_EDIT" "$src" 2>&1 >"$new"); then
        echo "jq: $(tr '\n' ' ' <<<"$err" | sed 's/^jq: //; s/ *$//')"; return 1
    fi
    lf_ssh "cat > $(shquote "$(lf_hp "$D_STAGE/config/settings.json")")" <"$new" >/dev/null 2>&1 ||
        { echo "the write failed"; return 1; }
    [ "$(lf_remote catfile "$D_STAGE/config/settings.json")" = "$(cat "$new")" ] ||
        { echo "it did not read back as written"; return 1; }
}

# The dead-man's bound while the restore runs: long enough for one install manifest; and,
# before the start, long enough for the start, its wait and its stable period.
lf_restore_deadline() {
    lf_max $((3 * ${D_SNAP_SECS:-0} + LAB_KICK_MARGIN)) "$LAB_RESTORE_DEADLINE"
}
lf_start_deadline() {
    lf_max $((LAB_SVC_TIMEOUT + LAB_START_WAIT + LAB_STABLE + LAB_KICK_MARGIN)) "$(lf_restore_deadline)"
}

# The run's own signal traps, after a restore deferred them; ignored to the end in the EXIT trap.
lf_restore_traps() {
    if [ "$LF_IN_EXIT" = 1 ]; then trap '' INT TERM HUP; else trap 'LF_SIGNALED=1; exit 130' INT TERM HUP; fi
}

# The staged app's log and its launcher's output into the device's results (app.log,
# launcher.log), the last LAB_APP_LOG_MAX bytes of each: the stage goes at the restore's end,
# and a device has little room to keep a long one. Nothing is written for a log that is absent.
lf_keep_app_log() {
    local f
    for f in lab.log:app.log launcher.log:launcher.log; do
        lf_remote taillog "$D_STAGE/${f%%:*}" "$LAB_APP_LOG_MAX" | tail -c "$LAB_APP_LOG_MAX" >"$D_OUT/${f#*:}"
        [ -s "$D_OUT/${f#*:}" ] || rm -f "$D_OUT/${f#*:}"
    done
}

# lf_restore [now]: bring the service back and prove the printer is as it was. Sets
# RESTORE_STATE ok | pending | failed and RESTORE_WHAT. INT, TERM and HUP wait until it ends,
# and its children run in a session of their own.
lf_restore() {
    local now="${1:-}" started waited=0 out what=() drm="" pid="" rc
    started=$(lf_now)
    [ "$LF_IN_EXIT" = 1 ] || trap 'LF_SIGNAL=130' INT TERM HUP
    LF_DETACH=1
    RESTORE_STATE=ok; RESTORE_WHAT=""
    lf_kicker_stop
    if [ "$now" != now ]; then
        while ! lf_idle; do
            waited=$(( $(lf_now) - started ))
            if [ -n "$LF_SIGNAL" ] || [ "$waited" -ge "$LAB_RESTORE_WAIT" ]; then
                RESTORE_STATE=pending
                RESTORE_WHAT="printer busy (print_stats.state=${D_STATE:-unreadable}) for ${waited}s; staged app left running"
                [ -z "$LF_SIGNAL" ] || RESTORE_WHAT+=" (interrupted)"
                lf_kick "$LAB_DEADMAN" || RESTORE_WHAT+="; the dead-man did not answer"
                lf_keep_app_log
                lf_restore_end; return 0
            fi
            lf_log "$D_NAME busy (${D_STATE:-unreadable}); restore waits ${LAB_RESTORE_POLL}s"
            lf_kick "$((LAB_DEADMAN + LAB_RESTORE_POLL))" >/dev/null
            sleep "$LAB_RESTORE_POLL"
        done
    fi
    # From here the dead-man is due within the restore's own bound, and stays armed until the
    # service's app is up. A kick that fails stops the restore where it is: the dead-man, or
    # whoever reads the quarantine, takes it from there.
    if ! lf_kick "$(lf_restore_deadline)"; then
        what+=("the dead-man did not answer"); lf_keep_app_log; lf_restore_end; return 0
    fi
    out=$(lf_remote killstage "$D_STAGE" "${D_LAUNCHER:-}" "$LAB_KILL_WAIT")
    lf_keep_app_log
    # Copying a long log takes time out of the dead-man's bound: give it back.
    if ! lf_kick "$(lf_restore_deadline)"; then
        what+=("the dead-man did not answer"); lf_restore_end; return 0
    fi
    if [ "$out" != "KILLED ok" ]; then
        what+=("staged app would not stop (${out:-no answer}); database and service left to the dead-man")
        lf_restore_end; return 0
    fi

    # With no app running, nothing but the staged app can have changed the install, the
    # backups or the database.
    # A run that never took the baseline (the stop failed) has nothing to compare.
    if [ ! -f "$D_OUT/before/manifest.txt" ]; then
        :
    elif lf_snapshot_install "$D_OUT/after"; then
        local final="$D_OUT/after" written
        # Config backups and config link targets are written back first, and the comparison
        # is made on what the device holds then. A changed link target is the real
        # settings.json (or another user file) written by the staged app: a failure even
        # once it is written back.
        if ! cmp -s "$D_OUT/before/backups.txt" "$D_OUT/after/backups.txt" ||
            ! cmp -s "$D_OUT/before/targets.txt" "$D_OUT/after/targets.txt"; then
            written=$(lf_restore_backups "$D_OUT/after")
            [ -z "$written" ] ||
                what+=("the staged app wrote the real $(tr '\n' ' ' <<<"$written" | sed 's/ $//') (written back)")
            final="$D_OUT/after/written-back"
            lf_snapshot_install "$final" || what+=("after-manifest unreadable")
        fi
        if ! cmp -s "$D_OUT/before/manifest.txt" "$final/manifest.txt"; then
            diff "$D_OUT/before/manifest.txt" "$final/manifest.txt" >"$D_OUT/after/manifest.diff"
            what+=("install manifest differs ($(grep -c '^[<>]' "$D_OUT/after/manifest.diff") lines, after/manifest.diff)")
        fi
        cmp -s "$D_OUT/before/backups.txt" "$final/backups.txt" || what+=("config backups differ after the restore")
        cmp -s "$D_OUT/before/targets.txt" "$final/targets.txt" || what+=("config link targets differ after the restore")
        # Anything else in the state directories: a moved state root, a device identity, a
        # stray .pre-restore beside the config, a safe-mode flag.
        if ! cmp -s "$D_OUT/before/states.txt" "$final/states.txt"; then
            diff "$D_OUT/before/states.txt" "$final/states.txt" >"$D_OUT/after/states.diff"
            what+=("state directories differ ($(grep -c '^[<>]' "$D_OUT/after/states.diff") lines, after/states.diff)")
        fi
    else
        what+=("after-manifest unreadable")
    fi
    [ -z "${D_REAL_WRITTEN:-}" ] || what+=("the staged app wrote the real $D_REAL_WRITTEN while it ran; stopped at once")
    if [ "${D_DB_BEFORE:-0}" = 1 ]; then
        if ! lf_kick "$(lf_restore_deadline)"; then
            what+=("the dead-man did not answer"); lf_restore_end; return 0
        fi
        lf_db_dump "$D_OUT/after/db" kick; rc=$?
        if [ "$rc" = 3 ]; then
            what+=("the dead-man did not answer"); lf_restore_end; return 0
        elif [ "$rc" = 0 ]; then
            lf_db_restore "$D_OUT/before/db" "$D_OUT/after/db" "$D_OUT/after/db-restore.log"; rc=$?
            case "$rc" in
                0) grep -q '^SKIP' "$D_OUT/after/db-restore.log" 2>/dev/null &&
                       lf_log "$D_NAME: database keys another client changed were left as that client wrote them" ;;
                2) what+=("Moonraker database differs after the restore") ;;
                3) what+=("the dead-man did not answer"); lf_restore_end; return 0 ;;
                4) what+=("Moonraker keys with a dot in their name changed and cannot be put back (after/db-restore.log)") ;;
                5) what+=("webcams the run removed are back only under a new uid, which settings naming the old one no longer reach: $(
                       sed -n 's/^REUID webcams \([^ ]*\) \(.*\)$/\1 is now \2/p' "$D_OUT/after/db-restore.log" |
                           paste -sd ';' | sed 's/;/; /g')") ;;
                *) what+=("Moonraker database restore failed") ;;
            esac
        else
            what+=("Moonraker database unreadable after the run")
        fi
    fi

    if ! lf_kick "$(lf_start_deadline)"; then
        what+=("the dead-man did not answer"); lf_restore_end; return 0
    fi
    out=$(lf_remote start "$(lf_start_cmd)" "$D_INSTALL" "$LAB_STABLE" "$LAB_START_WAIT" "$LAB_SVC_TIMEOUT" \
        "$D_STAGE")
    case "$out" in
        "START "[0-9]*) pid=${out#START } ;;
        *) what+=("service start: ${out:-no answer}") ;;
    esac
    # The dead-man stands down only once an app the start brought up runs.
    if [ -n "$pid" ]; then
        out=$(lf_remote disarm "$D_STAGE")
        case "$out" in
            DISARMED) ;;
            "DISARM busy") what+=("a service command still runs; the dead-man stays armed"); pid="" ;;
            *) what+=("the dead-man did not answer the disarm (${out:-no reply}); it may still be armed"); pid="" ;;
        esac
    fi
    if [ -n "${D_DRM_HOLDER:-}" ]; then
        drm=$(lf_remote drmrelease "$D_DRM" "$D_INSTALL" "$LAB_DRM_WAIT" "$D_DRM_HOLDER")
        [ "$drm" = "DRM held-by-app" ] || lf_log "$D_NAME: the restored app did not open $D_DRM; hold released"
        D_DRM_HOLDER=""
    fi
    D_STOPPED=0
    if [ -n "$pid" ]; then
        out=$(lf_remote inventory "$D_INSTALL")
        [ "$(sed -n 's/^VERSION //p' <<<"$out")" = "$D_VERSION" ] || what+=("installed version differs")
    fi
    if [ -n "${D_SNAP_BEFORE:-}" ]; then
        local after_snap
        after_snap=$(lf_snapshot lab-after "$D_OUT/after/plugin-state")
        if [ -z "$after_snap" ] ||
            ! "$LAB_SNAPSHOT" --diff-files "$LAB_SNAPSHOT_SECTIONS" \
                --diff "$D_SNAP_BEFORE" "$after_snap" >"$D_OUT/after/plugin-state.diff" 2>&1; then
            what+=("plugin-state snapshot differs (after/plugin-state.diff)")
        fi
    fi
    if [ -n "$pid" ]; then
        out=$(lf_remote rmstage "$D_STAGE" "$D_INSTALL")
        [ "$out" = "RMSTAGE ok" ] || what+=("stage dir $D_STAGE remains (${out:-no answer})")
    else
        what+=("stage dir $D_STAGE kept for the dead-man timer")
    fi
    lf_restore_end
}

# The end of every restore path: the verdict state. Signals stay deferred until
# lf_honor_signal, after the verdict: a signal before then would start a second restore.
lf_restore_end() {
    if [ "${#what[@]}" -gt 0 ]; then
        RESTORE_STATE=failed
        RESTORE_WHAT=$(IFS=';'; echo "${what[*]}" | sed 's/;/; /g')
    fi
    LF_DETACH=0
}

# Reports a restore that did not verify; 0 when it did.
lf_restore_verdict() {
    case "$RESTORE_STATE" in
        ok) return 0 ;;
        pending)
            # The staged app stays for the print; the dead-man timer, still armed, is what
            # brings the service back once nothing prints.
            D_STOPPED=0
            lf_quarantine "RESTORE PENDING" "$RESTORE_WHAT"
            lf_verdict RESTORE-PENDING "$RESTORE_WHAT" ;;
        *)
            local state
            D_STOPPED=0
            state=$(lf_remote state "$D_STAGE" "$D_INSTALL")
            lf_quarantine "RESTORE FAILED" "$RESTORE_WHAT; ${state:-device state unreadable}"
            lf_verdict RESTORE-FAILED "$RESTORE_WHAT; ${state:-device state unreadable}" ;;
    esac
    return 1
}

# The run's signal traps back once the device's restore and verdict are done, and exit for a
# signal deferred until then. A printer that is not as it was still says so in the exit code.
lf_honor_signal() {
    lf_restore_traps
    [ -n "$LF_SIGNAL" ] || return 0
    LF_SIGNALED=1
    if [ "$ANY_RESTORE" = 1 ]; then exit 5; fi
    exit "$LF_SIGNAL"
}

# The dead-man kicker: while the walk runs, extend the deadline every third of it, for at most
# LAB_WALK_CAP seconds, and stop when the runner is gone.
# It runs in a process group of its own, so stopping it also stops a kick in flight, which
# would otherwise land after the restore's shorter deadline and push it back out.
lf_kicker_start() {
    local every=$((LAB_DEADMAN / 3)) runner=$$
    [ "$every" -ge 1 ] || every=1
    set -m
    ( trap - INT TERM HUP
      t0=$(lf_now)
      while [ $(( $(lf_now) - t0 )) -lt "$LAB_WALK_CAP" ] && kill -0 "$runner" 2>/dev/null; do
          sleep "$every"
          kill -0 "$runner" 2>/dev/null || exit 0
          lf_kick "$LAB_DEADMAN" >/dev/null
      done ) >/dev/null 2>&1 &
    D_KICKER=$!
    set +m
}
# A TERM that reaches the kicker before its first command runs (a quick walk stops it at
# once) can be lost, so the stop is checked and repeated, and ends with KILL: a kicker left
# running would hold the wait, and the run, for up to LAB_WALK_CAP.
lf_kicker_stop() {
    local k=$D_KICKER i
    [ -n "$k" ] || return 0
    D_KICKER=""
    for i in 1 2 3 4 5 6 7 8 9 10; do
        kill -TERM -- "-$k" 2>/dev/null || kill -TERM "$k" 2>/dev/null
        lf_proc_gone "$k" && break
        sleep 0.1
    done
    lf_proc_gone "$k" || { kill -KILL -- "-$k" 2>/dev/null; kill -KILL "$k" 2>/dev/null; }
    wait "$k" 2>/dev/null
}

# 0 when <pid> has exited, reaped or not: no /proc entry, or a zombie (the state field follows
# the ") " that ends the command name).
lf_proc_gone() {
    local st
    [ -r "/proc/$1/stat" ] || return 0
    st=$(sed 's/.*) //' "/proc/$1/stat" 2>/dev/null | cut -d' ' -f1)
    [ -z "$st" ] || [ "$st" = Z ]
}

# The EXIT trap, run only in the runner itself (the trap line checks BASHPID: every child the
# runner forks keeps its traps until its first command or exec, and a signal in that window
# would run this in the child). <command> is what ran when the run ended. An end that is
# neither the run's own nor a signal is the runner failing: it says so, with that command
# and its line, and still restores the device. The restore runs in a subshell: inside a trap
# handler a bare `return` gives the status from before the trap, so every function the
# restore calls would read as failing.
# Test hook: fail here, as an unbound name under set -u would, when LAB_TEST_FAIL_AT names <point>.
lf_test_fail() { # <point>
    # shellcheck disable=SC2154  # unbound on purpose
    [ "${LAB_TEST_FAIL_AT:-}" != "$1" ] || : "$lab_test_unset"
}

lf_on_exit() { # <exit status> <command>
    local rc=$1 cmd="${2%%$'\n'*}" failed="" line
    trap '' INT TERM HUP
    trap - EXIT
    LF_IN_EXIT=1
    lf_kicker_stop
    if [ -z "$LF_DONE$LF_SIGNALED$LF_SIGNAL" ]; then
        line=$(grep -nF -- "$cmd" "$SELF" 2>/dev/null | cut -d: -f1 | paste -sd, -)
        failed="the runner failed (exit $rc) at line ${line:-unknown}: $cmd"
        echo "lab-farm: $failed" >&2
    fi
    # The subshell says it got to its end; a restore that died before then is itself a
    # restore failure, and the device stays quarantined until someone looks.
    local stopped=$D_STOPPED sentinel="$LAB_MUX_DIR/exit-restore.done"
    rm -f "$sentinel"
    ( lf_exit_restore "$rc" "$failed" "$sentinel" ); rc=$?
    if [ "$stopped" = 1 ] && [ ! -e "$sentinel" ]; then
        ( D_STOPPED=0
          lf_quarantine "RESTORE FAILED" "the restore itself failed (exit $rc); the dead-man timer may still be armed"
          lf_verdict RESTORE-FAILED "the restore itself failed (exit $rc); the dead-man timer may still be armed" )
        rc=5
    fi
    return "$rc"
}

lf_exit_restore() { # <exit status> <failure, or empty for a signal or the run's own end> <done file>
    local rc=$1 failed=$2
    [ -z "$failed" ] || rc=2
    if [ "$D_STOPPED" = 1 ]; then
        if [ -n "$failed" ]; then
            lf_log "$D_NAME: the runner failed with the service stopped; restoring"
        else
            lf_log "$D_NAME: interrupted with the service stopped; restoring"
        fi
        lf_test_fail restore
        if lf_idle; then lf_restore now; else
            RESTORE_STATE=pending
            RESTORE_WHAT="${failed:-interrupted} while the printer is busy; staged app left running, dead-man armed"
            lf_kick "$LAB_DEADMAN" || RESTORE_WHAT+="; the dead-man did not answer"
        fi
        [ -z "$failed" ] || [ "$RESTORE_STATE" != failed ] || RESTORE_WHAT="$failed; $RESTORE_WHAT"
        if lf_restore_verdict; then
            [ -z "$failed" ] || { lf_verdict NOT-A-PASS "$failed; restored"; rc=2; }
        else
            rc=5
        fi
    elif [ -n "$failed" ]; then
        # One row whatever the moment: the device's own when it has no verdict yet, else the
        # run's ("-"), so verdicts.tsv and the results never read as a quiet run.
        if [ -z "$D_NAME" ] || [ -s "$D_OUT/verdict.tsv" ]; then
            lf_release
            D_NAME=- D_OUT="$OUT/runner" D_VERSION="" D_RSS=""
        fi
        lf_verdict NOT-A-PASS "$failed"
    fi
    lf_release
    : >"$3"
    return "$rc"
}

# lf_inventory <dir>: the running app and its version. 1 when unreadable.
lf_inventory() {
    local out
    mkdir -p "$1"
    out=$(lf_remote inventory "$D_INSTALL") || true
    [ -n "$out" ] || return 1
    sed -n 's/^APP \([0-9]*\) .*/\1/p' <<<"$out" >"$1/app.txt"
    sed -n 's/^APP [0-9]* //p' <<<"$out" >"$1/exe.txt"
    sed -n 's/^VERSION //p' <<<"$out" >"$1/version.txt"
}

# --- CPU and memory -----------------------------------------------------------------------

# Every metric of a measurement against the row's budgets, one record. A value over its
# budget, or one the measurement should have given and did not, counts against the run.
# last_inside is the commit of the newest earlier record where that metric was inside.
LF_PERF_RECORD='
  [inputs | split("\t")
   | {name: .[0], value: ((.[1] | tonumber?) // null), budget: ((.[2] | tonumber?) // null), unit: .[3]}
   | .state = (if .value == null then "nosample" elif .budget == null then "nobudget"
               elif .value > .budget then "over" else "ok" end)
   | .name as $n
   | .last_inside = ([$prior[] | select(.kind == "perf" and .device == $device)
                      | select(any(.metrics[]; .name == $n and .state == "ok")) | .commit] | last)]
  | {ts: $ts, kind: "perf", device: $device, version: $version, commit: $commit, detail: $detail,
     verdict: (if any(.[]; .state == "over") then "OVER-BUDGET"
               elif any(.[]; .state == "nosample") then "NOT-MEASURED"
               elif any(.[]; .state == "nobudget") then "NO-BUDGET" else "IN-BUDGET" end),
     metrics: .}'
LF_PERF_LOG='.metrics[] | "\(.name) " +
    (if .state == "nosample" then "no usable sample"
     else "\(.value)\(.unit) " + (if .state == "nobudget" then "(no budget set)"
       else "(budget \(.budget)\(.unit)) " + (if .state == "over" then "OVER" else "ok" end) end) end)'
LF_PERF_COMMENT='. as $r | .metrics[] | select(.state == "over" or .state == "nosample")
    | "- **\($r.device)** " + (if .state == "over"
        then "OVER-BUDGET \(.name): \(.value)\(.unit) > \(.budget)\(.unit); " +
             (if .last_inside then "commits \(.last_inside[0:12])..\($r.commit[0:12]) since it was last inside"
              else "no earlier night inside on record, at \($r.commit[0:12])" end)
        else "NOT-MEASURED \(.name): no usable sample" +
             (if $r.detail == "" then "" else " (\($r.detail))" end) end)'

# lf_perf_rows <row index> <measurement output>: "name<TAB>value<TAB>budget<TAB>unit" per
# metric the row's build should give. A build with no mock has no print, unless the row
# budgets one, and a board under the print floor has none.
lf_perf_rows() {
    local i=$1 out=$2 phase name res b_print phases="start tour"
    b_print=$(lf_field "$i" print_budget_pct)
    PERF_IDLE="" PERF_PRINT="" PERF_PRINTOFF=""
    res=$(sed -n 's/^RESULT \(MEASURED.*\)/\1/p' <<<"$out")
    [ -z "$res" ] || perf_parse "$res"
    # shellcheck disable=SC2086
    printf 'cpu_idle\t%s\t%s\t%%\n' "${PERF_IDLE:+$(median $PERF_IDLE)}" "$(lf_field "$i" idle_budget_pct)"
    if ! grep -qx PRINTSKIP <<<"$out" && { [ -n "$b_print" ] || grep -qx 'MOCK 1' <<<"$out"; }; then
        phases+=" print"
        # shellcheck disable=SC2086
        printf 'cpu_print\t%s\t%s\t%%\n' "${PERF_PRINT:+$(median $PERF_PRINT)}" "$b_print"
        # shellcheck disable=SC2086
        printf 'cpu_print_anim_off\t%s\t%s\t%%\n' "${PERF_PRINTOFF:+$(median $PERF_PRINTOFF)}" \
            "$(lf_field "$i" print_anim_off_budget_pct)"
    fi
    for phase in $phases; do
        for name in rss:3 peak:4; do
            printf '%s_%s\t%s\t%s\t kB\n' "${name%:*}" "$phase" \
                "$(awk -v p="$phase" -v f="${name#*:}" '$1 == "MEM" && $2 == p { print $f }' <<<"$out")" \
                "$(lf_field "$i" "mem_budget_kb.${name%:*}_$phase")"
        done
    done
}

# Every whole record in LAB_RESULTS: a line cut short by a crash or a full disk is passed
# over, and costs no more than itself.
lf_history() {
    [ -z "$LAB_RESULTS" ] || [ ! -f "$LAB_RESULTS" ] || jq -Rc 'fromjson? | objects' "$LAB_RESULTS"
}

# lf_perf <row index>: measure the staged build on fresh instances in place of the walked
# one, inside the same stop and the same restore, then record it.
lf_perf() {
    local out="" why="" rec busy=0
    if ! lf_idle; then
        busy=1
    elif [ "$(lf_remote killstage "$D_STAGE" "$D_LAUNCHER" "$LAB_KILL_WAIT")" != "KILLED ok" ]; then
        why="the walked app would not stop"
    else
        lf_kicker_start
        out=$(lf_remote perf "$D_STAGE" "$(lf_field "$1" extra_flags)" "$SETTLE" "$LAB_PERF_WINDOW" \
            "$LAB_PERF_SAMPLES" "$LAB_PERF_TOUR_PAUSE" "$(lf_watch_url)" "$D_DRM" \
            "$D_MIN_PRINT_KB")
        lf_kicker_stop
        lf_remote taillog "$D_STAGE/perf/run.log" "$LAB_APP_LOG_MAX" >"$D_OUT/perf.log"
        [ -s "$D_OUT/perf.log" ] || rm -f "$D_OUT/perf.log"
        printf '%s\n' "$out" >"$D_OUT/perf.out"
        # A print that started meanwhile needs a UI while the restore waits for it.
        lf_idle || D_LAUNCHER=$(lf_remote launch "$D_STAGE" "$D_DRM" "$LAB_LAUNCH_WAIT" |
            sed -n 's/^LAUNCHER //p')
        # The reason in the device's own words, when it gave one.
        why=$(sed -n 's/^RESULT MEASURED.*(\(.*\))$/\1/p; s/^RESULT INCONCLUSIVE //p' <<<"$out")
        grep -q '^RESULT ' <<<"$out" || why="no answer from the device"
        ! grep -q '^RESULT SKIPPED ' <<<"$out" || busy=1
    fi
    # The owner's own print is no finding: one line, no exit code, nothing on #1910.
    if [ "$busy" = 1 ]; then
        echo "$D_NAME perf SKIPPED: the printer was busy"
        [ -z "$LAB_RESULTS" ] || jq -cn --arg ts "$(lf_ts)" --arg device "$D_NAME" --arg commit "$COMMIT" \
            '{ts: $ts, kind: "perf", device: $device, commit: $commit, verdict: "SKIPPED",
              detail: "the printer was busy", metrics: []}' >>"$LAB_RESULTS"
        return
    fi
    rec=$(lf_perf_rows "$1" "$out" | jq -Rnc --arg ts "$(lf_ts)" --arg device "$D_NAME" \
        --arg version "$(sed -n 's/^VERSION //p' <<<"$out")" --arg commit "$COMMIT" --arg detail "$why" \
        --slurpfile prior <(lf_history) "$LF_PERF_RECORD")
    # No record is no verdict, which must never read as a quiet night.
    if [ -z "$rec" ]; then
        echo "- **$D_NAME** NOT-MEASURED: the measurement could not be judged" | tee -a "$OUT/perf.txt"
        ANY_NOTPASS=1
        return
    fi
    printf '%s\n' "$rec" >"$D_OUT/perf.json"
    [ -z "$LAB_RESULTS" ] || printf '%s\n' "$rec" >>"$LAB_RESULTS"
    jq -r "$LF_PERF_LOG" <<<"$rec" | sed "s/^/$D_NAME /"
    jq -r "$LF_PERF_COMMENT" <<<"$rec" >>"$OUT/perf.txt"
    ! jq -e 'any(.metrics[]; .state == "over")' <<<"$rec" >/dev/null || ANY_FAIL=1
    ! jq -e 'any(.metrics[]; .state == "nosample")' <<<"$rec" >/dev/null || ANY_NOTPASS=1
}

# --- one device ---------------------------------------------------------------------------

lf_device() { # <row index>
    local out reason walk_rc pid free need bad why skipped
    lf_load "$1"
    D_OUT="$OUT/$D_NAME"; D_VERSION=""; D_RSS=""; D_LAUNCHER=""; D_DRM_HOLDER=""; D_REAL_WRITTEN=""
    D_SNAP_BEFORE=""; D_SNAP_SECS=0; D_KEEP_CLAIM=0; D_STOPPED=0; D_CLAIMED=0; D_DB_BEFORE=0
    RESTORE_STATE=ok; RESTORE_WHAT=""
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
        D_MR=$(lf_unloop "$D_MR")
    fi
    if ! lf_idle; then
        lf_verdict SKIPPED "printer not idle (print_stats.state=${D_STATE:-unreadable})"; return
    fi
    local pa_why
    pa_why=$(lf_pa_skip_reason)
    if [ -n "$pa_why" ]; then
        lf_verdict SKIPPED "$pa_why"; return
    fi
    if ! out=$("$HELIX_CLAIM" take "device:$D_NAME" lab-smoke --note "$D_HOST, Moonraker $D_MR" --pid "$$" 2>&1); then
        lf_verdict SKIPPED "claimed by another session: $(tr '\n' ' ' <<<"$out")"; return
    fi
    D_CLAIMED=1
    # Another run may have quarantined the device between the first look and the claim.
    if [ -f "$LAB_STATE/quarantine/$D_NAME" ]; then
        lf_verdict SKIPPED "quarantined: $(cat "$LAB_STATE/quarantine/$D_NAME")"; lf_release; return
    fi

    # Inventory: the app the service runs, and from where.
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
    if [ "$D_CAMERA_FORBIDDEN" = true ]; then
        # Settings that cannot be read could hide a camera, so they skip the device too.
        if ! jq -e 'type == "object"' "$D_OUT/before/settings.json" >/dev/null 2>&1; then
            lf_verdict SKIPPED "camera rule: settings.json unreadable"; lf_release; return
        fi
        if jq -e '[.. | objects | select((.id? | type) == "string" and (.id | test("^camera(:|$)"))
                   and (.enabled != false))] | length > 0' "$D_OUT/before/settings.json" >/dev/null 2>&1; then
            lf_verdict SKIPPED "camera on layout"; lf_release; return
        fi
    fi
    # Settings older than version 35 keep LED auto-state at the top level, where the stage edit
    # does not reach it.
    local cv
    cv=$(jq -r 'if type == "object" then (.config_version // 0 | if type == "number" then floor else 0 end)
                else empty end' "$D_OUT/before/settings.json" 2>/dev/null)
    if [ -n "$cv" ] && [ "$cv" -lt 35 ] 2>/dev/null; then
        lf_verdict SKIPPED "settings config_version $cv is older than 35"; lf_release; return
    fi
    D_SNAP_BEFORE=$(lf_snapshot lab-before "$D_OUT/before/plugin-state")
    [ -n "$D_SNAP_BEFORE" ] || { lf_verdict NOT-A-PASS "plugin-state snapshot failed"; lf_release; return; }

    if [ "$DRY_RUN" = 1 ]; then
        printf '%s plan: stage %s at %s:%s, stop (%s), launch, walk %s, restore, verify against %s\n' \
            "$D_NAME" "$PAYLOAD_DIR/$D_PLATFORM.tar" "$D_HOST" "$D_STAGE" "$D_STOP_VIA" \
            "$LAB_SOCK" "$D_OUT/before"
        lf_verdict PLANNED "dry run: checks passed, nothing stopped"
        lf_release; return
    fi

    # Stage beside the install. The service is still running; a failure here only removes
    # the stage. A stage a crashed run left behind goes first.
    out=$(lf_remote rmstage "$D_STAGE" "$D_INSTALL")
    if [ "$out" != "RMSTAGE ok" ]; then
        lf_verdict NOT-A-PASS "stage: ${out:-no answer}"; lf_release; return
    fi
    # The payload twice over (the upload and its unpacking), and room for the staged app's
    # logs.
    need=$(( $(stat -c %s "$PAYLOAD_DIR/$D_PLATFORM.tar") / 1024 * 2 + LAB_LOG_ROOM_KB ))
    free=$(lf_remote space "$D_STAGE")
    if [ -z "$free" ] || [ "$free" -lt "$need" ]; then
        lf_verdict SKIPPED "not enough space for the stage (${free:-unknown} KB free, $need KB needed)"
        lf_release; return
    fi
    if ! lf_ssh "mkdir -p $(shquote "$(lf_hp "$D_STAGE")") && cd $(shquote "$(lf_hp "$D_STAGE")") && tar -xf -" \
        <"$PAYLOAD_DIR/$D_PLATFORM.tar" >/dev/null 2>&1; then
        lf_remote rmstage "$D_STAGE" "$D_INSTALL" >/dev/null
        lf_verdict NOT-A-PASS "payload upload failed"; lf_release; return
    fi
    out=$(lf_remote prepare "$D_STAGE" "$D_INSTALL" "$(lf_config_list HELIX_USER_CONFIG_FILES)" \
        "$(lf_config_list HELIX_USER_CONFIG_DIRS)" "$([ "$D_STOP_VIA" = moonraker-service ] && echo 1 || echo 0)")
    if [ "$out" = "PREPARE ok" ] && ! why=$(lf_stage_settings); then
        out="PREPARE could not edit the stage's settings.json: $why"
    fi
    if [ "$out" != "PREPARE ok" ]; then
        lf_remote rmstage "$D_STAGE" "$D_INSTALL" >/dev/null
        case "$out" in
            "PREPARE skip: "*) lf_verdict SKIPPED "${out#PREPARE skip: }" ;;
            *) lf_verdict NOT-A-PASS "stage: ${out:-no answer}" ;;
        esac
        lf_release; return
    fi

    if ! lf_idle; then
        lf_remote rmstage "$D_STAGE" "$D_INSTALL" >/dev/null
        lf_verdict SKIPPED "printer not idle before the stop (print_stats.state=${D_STATE:-unreadable})"
        lf_release; return
    fi
    pa_why=$(lf_pa_skip_reason)
    if [ -n "$pa_why" ]; then
        lf_remote rmstage "$D_STAGE" "$D_INSTALL" >/dev/null
        lf_verdict SKIPPED "$pa_why"; lf_release; return
    fi
    # The yardstick of the restore, taken as late as it can be: the install and the app's
    # config backups right before the stop (the backups copied and checked against their
    # checksums), and a first database read to learn that Moonraker answers.
    if ! lf_snapshot_install "$D_OUT/before-stop" || ! lf_db_dump "$D_OUT/before-stop/db-probe"; then
        lf_remote rmstage "$D_STAGE" "$D_INSTALL" >/dev/null
        lf_verdict SKIPPED "Moonraker database or install manifest unreadable"; lf_release; return
    fi
    if ! bad=$(lf_capture_backups "$D_OUT/before-stop"); then
        lf_remote rmstage "$D_STAGE" "$D_INSTALL" >/dev/null
        lf_verdict SKIPPED "config backup $bad: the copy does not match its checksum"; lf_release; return
    fi
    if [ -n "$D_DRM" ]; then
        D_DRM_HOLDER=$(lf_remote drmhold "$D_DRM" "$((LAB_DEADMAN + LAB_RESTORE_WAIT))" | sed -n 's/^DRMHOLD //p')
    fi
    D_STOPPED=1
    lf_deadman_args
    out=$(lf_remote stoparm "$D_STAGE" "$D_INSTALL" "$LAB_DEADMAN" "$LAB_DEADMAN_TICK" \
        "$(lf_stop_cmd)" "$(lf_start_cmd)" "$LAB_SVC_TIMEOUT" "${DM_ARGS[4]}" "$LAB_DEADMAN_DEFER" \
        "$LAB_DEADMAN_DEFER_CAP")
    if grep -q '^STOPPED timeout' <<<"$out"; then
        # The stop's client was killed, but the service manager may still be stopping the app.
        # Wait for that, so the start below is not undone by it; an app that never exits leaves
        # the printer to the dead-man.
        out=$(lf_remote drain "$D_INSTALL" "$LAB_STOP_DRAIN")
        if [ "$out" != "DRAINED ok" ]; then
            RESTORE_STATE=failed
            RESTORE_WHAT="the service stop timed out and its app did not exit within ${LAB_STOP_DRAIN}s; stage kept, dead-man left armed"
            lf_kick "$(lf_restore_deadline)" || RESTORE_WHAT+="; the dead-man did not answer"
            lf_restore_verdict
            lf_release; lf_honor_signal; return
        fi
        lf_restore now
        lf_restore_verdict && lf_verdict NOT-A-PASS "the service stop timed out after ${LAB_SVC_TIMEOUT}s; restored"
        lf_release; lf_honor_signal; return
    fi
    if ! grep -q '^STOPPED ok' <<<"$out"; then
        lf_restore now
        lf_restore_verdict && lf_verdict NOT-A-PASS "the service did not stop ($(tr '\n' ' ' <<<"$out"))"
        lf_release; lf_honor_signal; return
    fi
    # The baseline of the restore, taken as the stopped service left the printer: what its
    # own stop wrote (a log line, a settings save) is part of it, and from here nothing but
    # the staged app writes the install, its config link targets, the backups or the
    # database.
    if ! lf_snapshot_install "$D_OUT/before" || ! bad=$(lf_capture_backups "$D_OUT/before"); then
        rm -f "$D_OUT/before/manifest.txt"
        lf_restore now
        lf_restore_verdict && lf_verdict NOT-A-PASS "baseline after the stop unreadable${bad:+ (copy of $bad does not match its checksum)}"
        lf_release; lf_honor_signal; return
    fi
    if ! lf_db_dump "$D_OUT/before/db"; then
        lf_restore now
        lf_restore_verdict && lf_verdict NOT-A-PASS "Moonraker database unreadable after the stop"
        lf_release; lf_honor_signal; return
    fi
    D_DB_BEFORE=1

    out=$(lf_remote launch "$D_STAGE" "$D_DRM" "$LAB_LAUNCH_WAIT")
    D_LAUNCHER=$(sed -n 's/^LAUNCHER //p' <<<"$out")
    pid=$(sed -n 's/^APP \([0-9][0-9]*\)$/\1/p' <<<"$out")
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
        lf_release; lf_honor_signal; return
    fi
    # The staged app must run on its own copies: a real config file that changed means it
    # reached through to the printer's, so it is stopped at once.
    D_REAL_WRITTEN=$(lf_changed_targets | tr '\n' ' ' | sed 's/ $//')
    if [ -n "$D_REAL_WRITTEN" ]; then
        lf_restore now
        lf_restore_verdict
        lf_release; lf_honor_signal; return
    fi

    # The walk, from here; its ctl runs on the device through the wrapper.
    local wrapper="$D_OUT/ctl"
    printf '#!/usr/bin/env bash\nexec %q --ctl-for %q "$@"\n' "$SELF" "$D_NAME" >"$wrapper"
    chmod +x "$wrapper"
    if lf_idle; then
        lf_kicker_start
        "$LAB_SMOKE" --bin "$wrapper" --moonraker "$D_MR" --out "$D_OUT/walk" "$LAB_SOCK" \
            >"$D_OUT/walk.log" 2>&1
        walk_rc=$?
        lf_kicker_stop
        lf_test_fail walk
    else
        walk_rc=3
    fi
    if [ "$walk_rc" = 4 ]; then
        # A modal the walk did not open: what it is, for whoever reads the run.
        ( lf_ctl_for "$D_NAME" ctl --json -s "$LAB_SOCK" ls ) >"$D_OUT/modal-ls.json" 2>&1
        ( lf_ctl_for "$D_NAME" ctl --json -s "$LAB_SOCK" screenshot "$D_OUT/modal.png" ) >/dev/null 2>&1
    fi
    D_REAL_WRITTEN=$(lf_changed_targets | tr '\n' ' ' | sed 's/ $//')
    if [ -n "$D_REAL_WRITTEN" ]; then
        lf_restore now
        lf_restore_verdict
        lf_release; lf_honor_signal; return
    fi
    case "$walk_rc" in
        0) reason="every screen passed"
           skipped=$(awk -F'\t' '$2 == "SKIP" {printf "%s%s", sep, $1; sep = ", "}' "$D_OUT/walk/summary.tsv" 2>/dev/null)
           [ -z "$skipped" ] || reason+="; not on this device: $skipped" ;;
        1) reason="walk failed: $(grep -m1 'FIRST FAILURE' "$D_OUT/walk.log" | sed 's/.*FIRST FAILURE: //')" ;;
        3) reason="printer busy during the walk" ;;
        *) reason="lab-smoke exit $walk_rc (not a pass)" ;;
    esac

    if [ "$RSS" = 1 ]; then
        ( lf_ctl_for "$D_NAME" ctl --json -s "$LAB_SOCK" navigate home ) >/dev/null 2>&1
        sleep "$SETTLE"
        D_RSS=$(lf_remote rss "$pid")
    fi
    [ "$PERF" = 0 ] || [ "$walk_rc" = 3 ] || lf_perf "$1"

    lf_restore
    lf_restore_verdict || { lf_release; lf_honor_signal; return; }
    case "$walk_rc" in
        0) lf_verdict PASS "$reason" ;;
        1) lf_verdict FAIL "$reason" ;;
        3) lf_verdict SKIPPED "$reason" ;;
        *) lf_verdict NOT-A-PASS "$reason" ;;
    esac
    lf_test_fail verdict
    lf_release
    lf_honor_signal
}

# --- the payloads, checked before any device is contacted ------------------------------------

lf_check_payload() { # <platform>
    local tar="$PAYLOAD_DIR/$1.tar" n
    [ -f "$tar" ] || { echo "lab-farm: no payload $tar (make lab-payload LAB_PLATFORM=$1)" >&2; return 1; }
    if [ "$(tar -xOf "$tar" bin/.lab-platform 2>/dev/null)" != "$1" ]; then
        echo "lab-farm: $tar was not packed for $1 (bin/.lab-platform says '$(tar -xOf "$tar" bin/.lab-platform 2>/dev/null)')" >&2
        return 1
    fi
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
    local devices="" i name idx rows=() plats=() p bad
    OUT=""; PAYLOAD_DIR="build/lab"; RSS=0; PERF=0; DRY_RUN=0; COMMIT=""
    while [ $# -gt 0 ]; do
        case "$1" in
            --devices) devices="${2-}"; shift 2 ;;
            --out) OUT="${2-}"; shift 2 ;;
            --payload-dir) PAYLOAD_DIR="${2-}"; shift 2 ;;
            --rss) RSS=1; shift ;;
            --perf) PERF=1; shift ;;
            --dry-run) DRY_RUN=1; shift ;;
            -h|--help) lf_usage; return 0 ;;
            -*) echo "lab-farm: unknown option $1" >&2; lf_usage; return 2 ;;
            *) [ -z "$COMMIT" ] || { lf_usage; return 2; }; COMMIT="$1"; shift ;;
        esac
    done
    [ -n "$COMMIT" ] || { lf_usage; return 2; }
    command -v jq >/dev/null || { echo "lab-farm: jq is required" >&2; return 2; }
    [ -f "$BUDGETS" ] || { echo "lab-farm: no device file at $BUDGETS" >&2; return 2; }
    farm_budgets "$BUDGETS" || { echo "lab-farm: cannot merge the device overlay" >&2; return 2; }
    export BUDGETS="$FARM_BUDGETS"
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
        bad=$(lf_stage_bad "$(lf_lab "$i" stage_dir)" "$(lf_lab "$i" install_dir)")
        [ -z "$bad" ] || { echo "lab-farm: row $(lf_field "$i" name): $bad" >&2; return 2; }
        lab_in_list "$p" "${plats[*]:-}" || plats+=("$p")
    done
    for p in "${plats[@]}"; do lf_check_payload "$p" || return 2; done

    [ -n "$OUT" ] || OUT="./lab-farm-$(date -u +%Y%m%dT%H%M%SZ)"
    mkdir -p "$OUT" || { echo "lab-farm: cannot create $OUT" >&2; return 2; }
    OUT=$(cd "$OUT" && pwd)
    LAB_MUX_DIR=$(mktemp -d "${TMPDIR:-/tmp}/labfarm.XXXXXX") && export LAB_MUX_DIR
    D_NAME=""; D_STOPPED=0; D_CLAIMED=0
    trap 'rc=$?; [ "$BASHPID" = "$$" ] || exit "$rc"; lf_on_exit "$rc" "$BASH_COMMAND"; rc=$?; rm -rf "$LAB_MUX_DIR"; farm_budgets_cleanup; exit "$rc"' EXIT
    lf_restore_traps

    for i in "${rows[@]}"; do lf_device "$i"; done

    if [ "$ANY_RESTORE" = 1 ]; then return 5; fi
    if [ "$ANY_FAIL" = 1 ]; then return 1; fi
    if [ "$ANY_NOTPASS" = 1 ]; then return 2; fi
    if [ "$ANY_PASS" = 1 ]; then return 0; fi
    return 3
}

# One compound command, read whole before any of it runs: bash reads a script as it goes, so an
# edit to this file during a run would otherwise feed the running shell whatever now sits at
# its old read offset.
{
    if [ "${1-}" = --ctl-for ]; then
        shift
        name="${1-}"; shift
        [ "${1-}" = -- ] && shift
        lf_ctl_for "$name" "$@"
        exit $?
    fi
    lf_main "$@"
    rc=$?
    LF_DONE=1
    exit "$rc"
}
