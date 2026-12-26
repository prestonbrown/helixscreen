# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# CPU and memory of a test instance on a printer. Sourced by scripts/perf-farm-check.sh and
# scripts/lab-farm.sh: PERF_REMOTE is the printer-side half, printed into the script each of
# them sends to the printer, and median, perf_parse and perf_samples_json read its answer.
#
# Every phase launches a fresh `--test` instance (mock printer: nothing moves or heats), since
# a running service may have dimmed its screen hours ago. The whole run of one instance has to
# fit inside the device's dim timeout.
#
# Percent of one core is (delta_jiffies / HZ) / window * 100. A jiffie delta is NOT a
# percentage unless the window is exactly one second. Memory is VmRSS and VmHWM (its peak) of
# that same instance, in kB.

median() { printf '%s\n' "$@" | sort -n | awk '{a[NR]=$1} END{print a[int((NR+1)/2)]}'; }
# perf_parse <"MEASURED ..." answer>: PERF_IDLE, PERF_PRINT and PERF_PRINTOFF, each phase's
# samples.
# shellcheck disable=SC2034  # read by the sourcing script
perf_parse() {
    PERF_IDLE=$(sed 's/.*idle=//;   s/ print=.*//' <<<"$1")
    PERF_PRINT=$(sed 's/.*[^f]print=//; s/ printoff=.*//' <<<"$1")
    PERF_PRINTOFF=$(sed 's/.*printoff=//; s/(.*//' <<<"$1")
}
perf_samples_json() { # "3.6 3.5" -> [3.6,3.5]
    jq -cn --arg v "$1" '$v | split(" ") | map(select(length > 0) | tonumber)'
}

# The printer-side half, POSIX sh that BusyBox runs: no `head -c`, no bare `head -N`.
#
# The caller sets these and then calls perf_phases:
#   BIN       the binary, as the app sees it
#   FLAGS     extra launch flags
#   HROOT     the host path of the root the app runs in (empty: no chroot)
#   WORK      a work dir as the app sees it, removed by perf_cleanup
#   SETTINGS  the settings.json each instance starts from, as the app sees it
#   GCODE     the only file the mock print may load, as the app sees it, or empty: the
#             printer's own first gcode, else the install's test gcode
#   MIN_PRINT_KB  a board with less total memory than this gets no print phase (a PRINTSKIP
#             line says so), or empty for no floor
#   SETTLE WINDOW SAMPLES IDLE_ONLY
#   PERF_ENV  more environment for the app (words without spaces)
#   SOCK      a ctl socket path, or empty: the build's screens are not toured
#   TOUR_PAUSE seconds on each screen of the tour
#   GO        a file that must still exist for another instance to start, or empty
# and defines perf_gate, called before each phase and about every 5 s inside one, which
# exits when the printer is not idle. Its exit path runs perf_cleanup.
#
# It prints "VERSION ...", "MOCK 0|1", "MEM <phase> <rss kB> <peak kB>" for the phases start,
# tour and print, and one "RESULT ..." line.
# shellcheck disable=SC2034  # sent to the printer by the sourcing script
read -r -d '' PERF_REMOTE <<'PERF_EOF'
say() { echo "RESULT $*"; }
cut_stat() { sed 's/.*) //' "$1" 2>/dev/null | awk '{print $12+$13}'; }

perf_init() {
    PROC="${HELIX_PROC_ROOT:-/proc}"
    UP=$(awk '{print $1}' /proc/uptime)
    TJ=$(awk '/^cpu0 /{s=0; for(i=2;i<=8;i++) s+=$i; print s}' /proc/stat)
    HZ=$(awk -v t="$TJ" -v u="$UP" 'BEGIN{r=t/u; if(r<160) print 100; else if(r<400) print 250; else print 1000}')
    # Unquoted as a command prefix, so a backgrounded launch execs straight into the app
    # and $! is the app's own PID, not a wrapper's.
    INROOT=""
    [ -n "$HROOT" ] && INROOT="chroot $HROOT"
    # Does this build carry the mock? Without it there is no print phase.
    HAS_MOCK=0
    strings -a "$HROOT$BIN" 2>/dev/null | grep -q HELIX_MOCK_AUTO_PRINT && HAS_MOCK=1
    echo "VERSION $($INROOT "$BIN" --version 2>/dev/null | head -n 1)"
    echo "MOCK $HAS_MOCK"
    # HWORK is WORK as the host sees it.
    HWORK="$HROOT$WORK"
    rm -rf "$HWORK"; mkdir -p "$HWORK/gc" "$HWORK/cfg" "$HWORK/cache" "$HWORK/home" "$HWORK/tmp"
    MYPID=""
}

perf_kill() {
    [ -n "$MYPID" ] && { kill "$MYPID" 2>/dev/null; sleep 3; kill -9 "$MYPID" 2>/dev/null; }
    MYPID=""
    # A killed instance leaves its ctl socket behind.
    [ -z "$SOCK" ] || rm -f "$HROOT$SOCK"
}
perf_cleanup() { perf_kill; rm -rf "$HWORK"; }

perf_ctl() { $INROOT "$BIN" ctl --json -s "$SOCK" "$@" 2>/dev/null; }

perf_mem() { # <phase>
    echo "MEM $1 $(awk '/^VmRSS:/ { r = $2 } /^VmHWM:/ { h = $2 } END { print r, h }' "$PROC/$MYPID/status" 2>/dev/null)"
}

# Sleeps <seconds>, asking perf_gate every 5 of them: a print that starts gets the screen back
# within that, not at the next phase.
perf_wait() {
    _left=$1
    case "$_left" in *.*) sleep "$_left"; _left=0 ;; esac
    while [ "$_left" -gt 5 ]; do
        sleep 5; _left=$((_left - 5))
        perf_gate
    done
    [ "$_left" = 0 ] || sleep "$_left"
    perf_gate
}

# A tour of the main screens on the running instance; nothing when a screen is refused.
perf_tour() {
    for _p in home controls filament settings advanced print-select home; do
        perf_ctl navigate "$_p" >/dev/null || return 0
        perf_wait "$TOUR_PAUSE"
    done
    perf_mem tour
}

# One phase: SAMPLES windows against a freshly launched instance, left in SAMPLED.
# measure <extra flags> <animations> <mock print: 0|1>; 1 when the instance gave no sample.
measure() {
    SAMPLED=""
    [ -z "$GO" ] || [ -e "$GO" ] || return 1
    rm -rf "$HWORK/cfg"; mkdir -p "$HWORK/cfg"
    # Copied inside the root: an install's settings.json may be a symlink that only
    # resolves there.
    $INROOT cp "$SETTINGS" "$WORK/cfg/settings-test.json" 2>/dev/null
    [ -f "$HWORK/cfg/settings-test.json" ] || return 1
    sed -i "s/\"animations_enabled\"[[:space:]]*:[[:space:]]*[a-z]*/\"animations_enabled\": $2/" "$HWORK/cfg/settings-test.json"
    # shellcheck disable=SC2086
    $INROOT env $PERF_ENV HELIX_CONFIG_DIR="$WORK/cfg" HELIX_MOCK_AUTO_PRINT="$3" \
        "$BIN" --test $FLAGS $1 ${SOCK:+--remote-socket "$SOCK"} \
        --log-level=warn --log-dest=file --log-file="$WORK/run.log" >/dev/null 2>&1 &
    MYPID=$!
    perf_wait "$SETTLE"
    [ -d "$PROC/$MYPID" ] || { MYPID=""; return 1; }
    _i=0
    while [ "$_i" -lt "$SAMPLES" ]; do
        _t0=$(awk '{print $1}' /proc/uptime); _a=$(cut_stat "$PROC/$MYPID/stat")
        perf_wait "$WINDOW"
        _t1=$(awk '{print $1}' /proc/uptime); _b=$(cut_stat "$PROC/$MYPID/stat")
        [ -n "$_a" ] && [ -n "$_b" ] || { MYPID=""; return 1; }
        # The window as it ran: asking about the print takes time of its own.
        SAMPLED="$SAMPLED $(awk -v d="$((_b - _a))" -v h="$HZ" -v t0="$_t0" -v t1="$_t1" -v w="$WINDOW" \
            'BEGIN{if (t1 > t0) w = t1 - t0; printf "%.1f", d/h/w*100}')"
        _i=$((_i + 1))
    done
    return 0
}

# A print phase counts only when the instance says it is printing: a mock print that never
# started costs what idle costs.
perf_print_phase() { # <animations>
    measure "--sim-speed 3 --gcode-file $LONG" "$1" 1 || { perf_kill; SAMPLED=""; return 0; }
    if [ -n "$SOCK" ]; then
        case "$(perf_ctl get print_state)" in
            *'"value":"printing"'*) ;;
            *) perf_kill; SAMPLED=""; return 0 ;;
        esac
    fi
    [ "$1" = false ] || perf_mem print
    perf_kill
}

perf_phases() {
    perf_gate
    measure "" true 0 || { perf_kill; say "INCONCLUSIVE idle instance died within ${SETTLE}s"; return 0; }
    IDLE=$SAMPLED
    perf_mem start
    [ -z "$SOCK" ] || perf_tour
    perf_kill

    if [ "$IDLE_ONLY" = "true" ] || [ "$HAS_MOCK" = "0" ]; then
        _why=$([ "$HAS_MOCK" = "0" ] && echo " (no mock in this build)" || echo "")
        say "MEASURED hz=$HZ idle=$IDLE print= printoff=$_why"
        return 0
    fi

    _mem=$(awk '/^MemTotal:/ {print $2}' "$PROC/meminfo" 2>/dev/null)
    if [ -n "$MIN_PRINT_KB" ] && [ -n "$_mem" ] && [ "$_mem" -lt "$MIN_PRINT_KB" ]; then
        echo PRINTSKIP
        say "MEASURED hz=$HZ idle=$IDLE print= printoff= (no print phase: $_mem KB of memory, under $MIN_PRINT_KB)"
        return 0
    fi

    # A long name is the point: overflow is what starts the scroll animation.
    GC=""
    if [ -n "$GCODE" ]; then
        [ -f "$HROOT$GCODE" ] && GC="$HROOT$GCODE"
    else
        # First match in this order: the printer's own files as the app sees them, then as
        # the host does, then the install's test gcode. ls sorts its operands, so the order
        # is kept by testing each candidate in turn.
        _inst=$(dirname "$(dirname "$BIN")")
        for _root in "$HROOT" "${R:-}"; do
            for _gc in "$_root"/usr/data/printer_data/gcodes/*.gcode "$_root"/mnt/UDISK/printer_data/gcodes/*.gcode \
                    "$_root"/usr/data/printer_data/gcodes/**/*.gcode "$_root"/usr/data/gcodes/*.gcode \
                    "$_root"/root/printer_data/gcodes/*.gcode; do
                [ -f "$_gc" ] && { GC="$_gc"; break 2; }
            done
        done
        [ -n "$GC" ] || { [ -f "$HROOT$_inst/assets/test_gcodes/3DBenchy.gcode" ] &&
            GC="$HROOT$_inst/assets/test_gcodes/3DBenchy.gcode"; }
    fi
    if [ -z "$GC" ]; then
        say "MEASURED hz=$HZ idle=$IDLE print= printoff= (no gcode on device for the print phase)"
        return 0
    fi
    LONG="$WORK/gc/Delta_filament_barrel_base_Hyper_PLA_49m_overflowing_name.gcode"
    # A link, not a copy, where the app can follow one: /tmp is RAM, and a large gcode copied
    # there squeezes a small board. A file outside the app's root has to be copied in.
    case "$GC" in
        "$HROOT"/*) ln -s "${GC#"$HROOT"}" "$HROOT$LONG" 2>/dev/null || cp "$GC" "$HROOT$LONG" 2>/dev/null ;;
        *) cp "$GC" "$HROOT$LONG" 2>/dev/null ;;
    esac || { say "MEASURED hz=$HZ idle=$IDLE print= printoff= (could not stage a gcode)"; return 0; }

    perf_gate
    perf_print_phase true; PRINT=$SAMPLED
    perf_gate
    perf_print_phase false; PRINTOFF=$SAMPLED
    say "MEASURED hz=$HZ idle=$IDLE print=$PRINT printoff=$PRINTOFF"
}
PERF_EOF
