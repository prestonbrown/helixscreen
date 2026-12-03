#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Pre-release CPU budget check across the physical test farm.
#
# Steady-state CPU cost is invisible to ordinary CI: every gate we have runs on an
# x86 runner where a wasted 30 Hz repaint costs nothing measurable. On a printer
# host sharing two cores with Klipper's motion queue, the same repaint is the
# difference between a print finishing and an MCU timer shutdown. This measures
# that number on the hardware where it decides outcomes.
#
# Run it from a host that reaches the fleet and stays up. PERF_SSH_OPTS adds ssh options,
# such as -o ProxyJump=user@host from off the printers' network. A device whose budget row
# names password_env uses sshpass with that variable; every other device uses keys.
#
# Devices are the rows of config/perf_budgets.json, plus those of config/perf_budgets.local.json
# when it exists (untracked: rows naming private hosts).
#
# PERF_RESULTS names a file to append one JSON record per device to: its status, the raw
# samples of each phase, its budgets and the version the device reported.
# perf-farm-scheduled.sh keeps those records across runs.
#
#   0  every device inside budget
#   1  a device over budget
#   2  a device produced no usable sample - NOT a pass
#
# ---------------------------------------------------------------------------
# Why there is a print-active phase, and why it is the important one
# ---------------------------------------------------------------------------
# An idle-only gate would have passed a machine exhibiting #1440. Measured on a
# K1C: idle 6.5%, active print with a short filename 12.5%, active print with a
# 58-character filename 26.4%. The cost lives in the print path, and specifically
# in animations whose per-frame invalidation scales with how much text overflows.
#
# So the print phase deliberately uses a LONG filename. A short one does not
# overflow its label, no scroll animation starts, and the regression this gate
# exists to catch is invisible.
#
# It also samples with animations OFF. That is the sharpest probe available: with
# the preference off, any remaining per-frame animation is one that ignores it,
# which is exactly the defect class #1440 turned out to be. On the unfixed build
# roughly 8 points of one core survived animations_enabled=false.
#
# Nothing physical happens. The mock printer drives a simulated print with no
# motion, heat or extrusion, so this is safe to run against a live printer that
# is not currently printing - which the script verifies before it touches
# anything.
#
# ---------------------------------------------------------------------------
# Constraints worth knowing before editing
# ---------------------------------------------------------------------------
# * Which binary a phase measures: idle cost is measured on release binaries,
#   which are what users run; print-load cost on dev cross builds, because a
#   HELIX_PACKAGING=1 release leaves the mock backends out and cannot drive the
#   simulated print.
# * Mocks are compiled out of the CC1 build (mk/cross.mk, ENABLE_MOCKS := no), so
#   CC1 can only be measured idle. Any device may join it; the probe checks.
# * assets/test_gcodes/ is stripped from release payloads, so HELIX_MOCK_AUTO_PRINT
#   alone finds no file and never starts a print. Pass --gcode-file explicitly.
#   Any gcode on the device will do; the gate copies one under the name it wants.
# * A fresh instance starts with the screen awake. The running service may have
#   dimmed hours ago, which is why every phase hand-launches rather than sampling
#   whatever is on screen. The whole run must fit inside the device's dim timeout.
# * Percent of one core is (delta_jiffies / HZ) / window * 100. A jiffie delta is
#   NOT a percentage unless the window is exactly one second.
# * A device row may name a "chroot": the root the service runs the app under.
#   Then binary and every path the app sees are paths inside that root, the app
#   is launched with `chroot <root>`, and its config and work dirs live in the
#   root's /tmp. Paths the host reads directly are prefixed with the root.

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUDGETS="${BUDGETS:-$HERE/../config/perf_budgets.json}"
WINDOW="${WINDOW:-10}"
SETTLE="${SETTLE:-30}"
SAMPLES="${SAMPLES:-2}"
ONLY="${ONLY:-}"
IDLE_ONLY="${IDLE_ONLY:-false}"
# shellcheck source=lib/farm_devices.sh
. "$HERE/lib/farm_devices.sh"
farm_ssh_opts "${PERF_SSH_OPTS:-}"

RED=$'\033[0;31m'; GREEN=$'\033[0;32m'; YELLOW=$'\033[0;33m'
CYAN=$'\033[0;36m'; BOLD=$'\033[1m'; RESET=$'\033[0m'

command -v jq >/dev/null || { echo "${RED}jq is required${RESET}" >&2; exit 2; }
[[ -f "$BUDGETS" ]] || { echo "${RED}No budget file at $BUDGETS${RESET}" >&2; exit 2; }
# Rows in config/perf_budgets.local.json, when it exists, join the tracked ones.
farm_budgets "$BUDGETS" || { echo "${RED}Cannot merge the device overlay${RESET}" >&2; exit 2; }
BUDGETS="$FARM_BUDGETS"
trap farm_budgets_cleanup EXIT

# Everything below runs ON the device under whatever /bin/sh it has. BusyBox-safe:
# no `pgrep -x`, no `head -c`, no bare `head -N`. The comm field is stripped before
# indexing so a process name containing a space cannot shift utime/stime.
read -r -d '' REMOTE <<'REMOTE_EOF'
set -u
BIN="$1"; FLAGS="$2"; STOP="$3"; START="$4"; SETTLE="$5"; WINDOW="$6"; SAMPLES="$7"; IDLE_ONLY="$8"
CHROOT="${9:-}"
# Unquoted as a command prefix, so a backgrounded launch execs straight into the app
# and $! is the app's own PID, not a wrapper's.
INROOT=""
[ -n "$CHROOT" ] && INROOT="chroot $CHROOT"

say() { echo "RESULT $*"; }
find_pid() { ps w 2>/dev/null | grep '[h]elix-screen' | grep -v watchdog | grep -v ' ctl ' \
             | awk '{print $1}' | head -n 1; }
cut_stat() { sed 's/.*) //' "$1" 2>/dev/null | awk '{print $12+$13}'; }

UP=$(awk '{print $1}' /proc/uptime)
TJ=$(awk '/^cpu0 /{s=0; for(i=2;i<=8;i++) s+=$i; print s}' /proc/stat)
HZ=$(awk -v t="$TJ" -v u="$UP" 'BEGIN{r=t/u; if(r<160) print 100; else if(r<400) print 250; else print 1000}')

# Never disturb a machine that is mid-print, so only a state known to be idle passes: a
# state it cannot read or does not know is a refusal too. Not every board has curl.
# Asked again right before the stop and before each phase, since a print can start at any
# time. A refusal after the stop ends the run, and the EXIT trap brings the UI back. A print
# started inside a phase stays without its UI until that phase ends. Called at the top level
# only: inside $(measure ...) its exit would end just the subshell.
QUERY="http://127.0.0.1:7125/printer/objects/query?print_stats"
refuse_unless_idle() {
    STATE=$( { curl -s --max-time 5 "$QUERY" 2>/dev/null || wget -q -T 5 -O - "$QUERY" 2>/dev/null; } \
            | sed -n 's/.*"state"[[:space:]]*:[[:space:]]*"\([a-z_]*\)".*/\1/p')
    case "$STATE" in
        standby|complete|cancelled|error) return 0 ;;
        printing|paused) say "SKIPPED the printer is busy (print_stats.state=$STATE)" ;;
        "") say "SKIPPED could not read print_stats.state from Moonraker" ;;
        *) say "SKIPPED unknown print_stats.state=$STATE" ;;
    esac
    exit 0
}
refuse_unless_idle

[ -n "$STOP" ] && [ -n "$START" ] && [ -n "$BIN" ] || { say "SKIPPED no service control configured"; exit 0; }

# Does this build carry the mock? CC1 ships without it and cannot do the print phase.
HAS_MOCK=0
strings -a "$CHROOT$BIN" 2>/dev/null | grep -q HELIX_MOCK_AUTO_PRINT && HAS_MOCK=1
echo "VERSION $($INROOT "$BIN" --version 2>/dev/null | head -n 1)"

# WORK is the path the app sees; HWORK is the same directory as the host sees it.
WORK=/tmp/.hsperf
HWORK="$CHROOT$WORK"
rm -rf "$HWORK"; mkdir -p "$HWORK/gc" "$HWORK/cfg"
MYPID=""

WATCHER=""
restore() {
    [ -n "$WATCHER" ] && kill "$WATCHER" 2>/dev/null
    [ -n "$MYPID" ] && { kill "$MYPID" 2>/dev/null; sleep 3; kill -9 "$MYPID" 2>/dev/null; }
    rm -rf "$HWORK"
    sh -c "$START" >/dev/null 2>&1
    sleep 4
    if [ -n "$(find_pid)" ]; then echo "RESTORED ok"; else echo "RESTORED FAILED"; fi
}
refuse_unless_idle
trap restore EXIT HUP INT TERM
# A dropped SSH connection sends no signal to a shell with no terminal, so the run would
# carry on and leave test instances beside the restarted service. The watcher writes to
# the connection; once a write fails the connection is gone, and it ends the run so the
# trap brings the service back.
( trap '' PIPE; while echo KEEPALIVE 2>/dev/null; do sleep 2; done; kill -TERM $$ 2>/dev/null ) &
WATCHER=$!

sh -c "$STOP" >/dev/null 2>&1
sleep 5

# One sample = SAMPLES windows against a freshly launched instance.
measure() {
    _extra="$1"; _anim="$2"; _auto="${3:-0}"
    rm -rf "$HWORK/cfg"; mkdir -p "$HWORK/cfg"
    # Copied inside the root: an install's settings.json may be a symlink that only
    # resolves there.
    $INROOT cp "$(dirname "$(dirname "$BIN")")/config/settings.json" "$WORK/cfg/settings-test.json" 2>/dev/null
    [ -f "$HWORK/cfg/settings-test.json" ] || return 1
    sed -i "s/\"animations_enabled\"[[:space:]]*:[[:space:]]*[a-z]*/\"animations_enabled\": $_anim/" "$HWORK/cfg/settings-test.json"
    # shellcheck disable=SC2086
    HELIX_CONFIG_DIR="$WORK/cfg" HELIX_MOCK_AUTO_PRINT="$_auto" \
        $INROOT $BIN --test $FLAGS $_extra \
        --log-level=warn --log-dest=file --log-file="$WORK/run.log" >/dev/null 2>&1 &
    MYPID=$!
    sleep "$SETTLE"
    [ -d "/proc/$MYPID" ] || { MYPID=""; return 1; }
    _out=""; _i=0
    while [ "$_i" -lt "$SAMPLES" ]; do
        _a=$(cut_stat "/proc/$MYPID/stat"); sleep "$WINDOW"; _b=$(cut_stat "/proc/$MYPID/stat")
        [ -n "$_a" ] && [ -n "$_b" ] || { MYPID=""; return 1; }
        _out="$_out $(awk -v d="$((_b - _a))" -v h="$HZ" -v w="$WINDOW" 'BEGIN{printf "%.1f", d/h/w*100}')"
        _i=$((_i + 1))
    done
    kill "$MYPID" 2>/dev/null; sleep 3; kill -9 "$MYPID" 2>/dev/null; MYPID=""
    echo "$_out"
    return 0
}

refuse_unless_idle
IDLE=$(measure "" true 0) || { say "INCONCLUSIVE idle instance died within ${SETTLE}s"; exit 0; }

if [ "$IDLE_ONLY" = "true" ] || [ "$HAS_MOCK" = "0" ]; then
    _why=$([ "$HAS_MOCK" = "0" ] && echo " (no mock in this build)" || echo "")
    say "MEASURED hz=$HZ idle=$IDLE print= printoff=$_why"
    exit 0
fi

# A long name is the point: overflow is what starts the scroll animation.
# First match in this order: the printer's own files, then the install's test gcode.
# ls sorts its operands, so the order is kept by testing each candidate in turn.
GC=""
for _gc in "$CHROOT"/usr/data/printer_data/gcodes/*.gcode "$CHROOT"/mnt/UDISK/printer_data/gcodes/*.gcode \
        "$CHROOT"/usr/data/printer_data/gcodes/**/*.gcode "$CHROOT"/usr/data/gcodes/*.gcode \
        "$CHROOT"/root/printer_data/gcodes/*.gcode \
        "$CHROOT$(dirname "$(dirname "$BIN")")/assets/test_gcodes/3DBenchy.gcode"; do
    [ -f "$_gc" ] && { GC="${_gc#"$CHROOT"}"; break; }
done
if [ -z "$GC" ]; then
    say "MEASURED hz=$HZ idle=$IDLE print= printoff= (no gcode on device for the print phase)"
    exit 0
fi
LONG="$WORK/gc/Delta_filament_barrel_base_Hyper_PLA_49m_overflowing_name.gcode"
# A link, not a copy: /tmp is RAM, and a large gcode copied there squeezes a small board.
ln -s "$GC" "$CHROOT$LONG" 2>/dev/null || cp "$CHROOT$GC" "$CHROOT$LONG" 2>/dev/null || { say "MEASURED hz=$HZ idle=$IDLE print= printoff= (could not stage a gcode)"; exit 0; }

refuse_unless_idle
PRINT=$(measure "--sim-speed 3 --gcode-file $LONG" true 1)  || PRINT=""
refuse_unless_idle
PRINTOFF=$(measure "--sim-speed 3 --gcode-file $LONG" false 1) || PRINTOFF=""
say "MEASURED hz=$HZ idle=$IDLE print=$PRINT printoff=$PRINTOFF"
REMOTE_EOF

median() { printf '%s\n' "$@" | sort -n | awk '{a[NR]=$1} END{print a[int((NR+1)/2)]}'; }

overall=0
declare -a SUMMARY=()
PERF_RESULTS="${PERF_RESULTS:-}"
RUN_TS="${PERF_RUN_TS:-$(date -u +%Y-%m-%dT%H:%M:%SZ)}"

samples_json() { # "3.6 3.5" -> [3.6,3.5]
    jq -cn --arg v "$1" '$v | split(" ") | map(select(length > 0) | tonumber)'
}

# record <device index> <name> <status> [detail version idle print printoff]
record() {
    [[ -n "$PERF_RESULTS" ]] || return 0
    jq -cn --arg ts "$RUN_TS" --arg device "$2" --arg status "$3" --arg detail "${4:-}" \
        --arg version "${5:-}" --argjson idle "$(samples_json "${6:-}")" \
        --argjson print "$(samples_json "${7:-}")" --argjson poff "$(samples_json "${8:-}")" \
        --argjson budget "$(jq -c ".devices[$1] | {idle: .idle_budget_pct, print: .print_budget_pct,
                                    print_anim_off: .print_anim_off_budget_pct}" "$BUDGETS")" \
        '{ts: $ts, device: $device, status: $status, version: $version, detail: $detail,
          idle: $idle, print: $print, print_anim_off: $poff, budget: $budget}' >>"$PERF_RESULTS"
}

score() { # name phase values budget
    local name="$1" phase="$2" vals="$3" budget="$4" med
    [[ -z "${vals// }" ]] && { printf '    %-9s %sno sample%s\n' "$phase" "$YELLOW" "$RESET"; return 2; }
    # shellcheck disable=SC2086
    med=$(median $vals)
    if awk -v m="$med" -v b="$budget" 'BEGIN{exit !(m > b)}'; then
        printf '    %-9s %sOVER%s %s%% > %s%%   [%s ]\n' "$phase" "$RED" "$RESET" "$med" "$budget" "$vals"
        return 1
    fi
    printf '    %-9s %sok%s   %s%% (budget %s%%)   [%s ]\n' "$phase" "$GREEN" "$RESET" "$med" "$budget" "$vals"
    return 0
}

for i in $(seq 0 $(($(jq -r '.devices | length' "$BUDGETS") - 1))); do
    name=$(jq -r ".devices[$i].name" "$BUDGETS")
    [[ -n "$ONLY" && "$ONLY" != "$name" ]] && continue
    # A row with no idle budget is not a perf device (a lab-farm-only row).
    [[ -n "$(jq -r ".devices[$i].idle_budget_pct // empty" "$BUDGETS")" ]] || continue
    host=$(jq -r  ".devices[$i].ssh" "$BUDGETS")
    bin=$(jq -r   ".devices[$i].binary // \"\"" "$BUDGETS")
    stop=$(jq -r  ".devices[$i].service_stop // \"\"" "$BUDGETS")
    start=$(jq -r ".devices[$i].service_start // \"\"" "$BUDGETS")
    flags=$(jq -r ".devices[$i].extra_flags // \"\"" "$BUDGETS")
    croot=$(jq -r ".devices[$i].chroot // \"\"" "$BUDGETS")
    b_idle=$(jq -r ".devices[$i].idle_budget_pct" "$BUDGETS")
    b_print=$(jq -r ".devices[$i].print_budget_pct // empty" "$BUDGETS")
    b_poff=$(jq -r  ".devices[$i].print_anim_off_budget_pct // empty" "$BUDGETS")

    farm_device_ssh "$BUDGETS" "$i"

    printf '%s%-6s%s\n' "$BOLD" "$name" "$RESET"
    if ! "${FARM_SSH[@]}" "${FARM_SSH_OPTS[@]}" "$host" true 2>/dev/null; then
        printf '    %sUNREACHABLE%s (%s)\n' "$RED" "$RESET" "$host"
        SUMMARY+=("$name UNREACHABLE"); overall=2; record "$i" "$name" unreachable "$host"; continue
    fi

    out=$("${FARM_SSH[@]}" "${FARM_SSH_OPTS[@]}" "$host" \
          "sh -s -- '$bin' '$flags' '$stop' '$start' $SETTLE $WINDOW $SAMPLES $IDLE_ONLY '$croot'" \
          <<<"$REMOTE" 2>/dev/null)
    res=$(grep '^RESULT ' <<<"$out" | head -n 1 | sed 's/^RESULT //')
    restored=$(grep '^RESTORED ' <<<"$out" | head -n 1 | sed 's/^RESTORED //')
    version=$(grep '^VERSION ' <<<"$out" | head -n 1 | sed 's/^VERSION //')

    if [[ -n "$restored" && "$restored" != "ok" ]]; then
        printf '    %sSERVICE DID NOT RESTART%s - fix this device by hand before anything else\n' "$RED" "$RESET"
        SUMMARY+=("$name SERVICE-DOWN"); overall=2
        record "$i" "$name" service_down "$res" "$version"; continue
    fi

    case "$res" in
        MEASURED*)
            idle=$(sed 's/.*idle=//;   s/ print=.*//'    <<<"$res")
            pr=$(sed   's/.*[^f]print=//; s/ printoff=.*//' <<<"$res")
            poff=$(sed 's/.*printoff=//; s/(.*//' <<<"$res")
            worst=0
            score "$name" idle     "$idle" "$b_idle";                     r=$?; [[ $r -gt $worst ]] && worst=$r
            if [[ -n "$b_print" && "$IDLE_ONLY" != "true" ]]; then
                score "$name" print    "$pr"   "$b_print";                r=$?; [[ $r -gt $worst ]] && worst=$r
                score "$name" print-off "$poff" "$b_poff";                r=$?; [[ $r -gt $worst ]] && worst=$r
            fi
            case $worst in
                0) SUMMARY+=("$name ok"); status=ok ;;
                1) SUMMARY+=("$name OVER BUDGET"); status=over; [[ $overall -eq 0 ]] && overall=1 ;;
                *) SUMMARY+=("$name INCOMPLETE"); status=incomplete; overall=2 ;;
            esac
            record "$i" "$name" "$status" "$res" "$version" "$idle" "$pr" "$poff" ;;
        SKIPPED*|INCONCLUSIVE*|"")
            printf '    %s%s%s\n' "$YELLOW" "${res:-NO RESPONSE}" "$RESET"
            SUMMARY+=("$name ${res:-NO-RESPONSE}"); overall=2
            status=$(tr '[:upper:]' '[:lower:]' <<<"${res%% *}"); record "$i" "$name" "${status:-no_response}" "$res" "$version" ;;
        *)  printf '    %sUNPARSED:%s %s\n' "$YELLOW" "$RESET" "$res"
            SUMMARY+=("$name UNPARSED"); overall=2; record "$i" "$name" unparsed "$res" "$version" ;;
    esac
done

echo
printf '%s=== summary ===%s\n' "$CYAN" "$RESET"
printf '  %s\n' "${SUMMARY[@]}"
case "$overall" in
    0) printf '%sAll devices within budget.%s\n' "$GREEN" "$RESET" ;;
    1) printf '%sAt least one device is over budget.%s\n' "$RED" "$RESET" ;;
    2) printf '%sAt least one device produced no usable sample. Not a pass.%s\n' "$YELLOW" "$RESET" ;;
esac
exit "$overall"
