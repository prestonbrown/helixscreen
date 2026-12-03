#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/lab-farm.sh against a fixture device: the device's "/" is $DEV (LAB_DEVICE_ROOT),
# ssh runs the printer-side half here, and the HelixScreen processes are stand-ins whose
# /proc entries live under $DEV/proc. curl answers print_stats and the Moonraker database from
# files; lab-smoke, the plugin-state snapshot and helix-claim are stubs that log their calls.

setup() {
    load helpers
    FARM="$BATS_TEST_DIRNAME/../../scripts/lab-farm.sh"
    export FIX="$BATS_TEST_TMPDIR/fix" DEV="$BATS_TEST_TMPDIR/dev"
    export LAB_DEVICE_ROOT="$DEV" PIDS="$BATS_TEST_TMPDIR/pids"
    export SSH_LOG="$BATS_TEST_TMPDIR/ssh.log" CURL_LOG="$BATS_TEST_TMPDIR/curl.log"
    export CLAIM_LOG="$BATS_TEST_TMPDIR/claim.log" SVC_LOG="$BATS_TEST_TMPDIR/svc.log"
    export WALK_LOG="$BATS_TEST_TMPDIR/walk.log" CTL_LOG="$BATS_TEST_TMPDIR/ctl.log"
    export UNEXPECTED="$BATS_TEST_TMPDIR/unexpected" DB="$BATS_TEST_TMPDIR/db.json"
    export TURN="$BATS_TEST_TMPDIR/turn" APP_INSTALL=/opt/helix
    export BUDGETS="$BATS_TEST_TMPDIR/budgets.json" OUT="$BATS_TEST_TMPDIR/out"
    export LAB_STATE="$BATS_TEST_TMPDIR/state" PAY="$BATS_TEST_TMPDIR/payload"
    # Every device-side wait counts rounds of a mocked sleep (a twentieth of a second each)
    # while the fixtures work in real time, so a wait that should end on an event gets rounds
    # enough for a loaded machine: it ends at the event, and only a broken run pays for them.
    # A case that needs a wait to run out sets a small bound of its own.
    export LAB_STABLE=0 LAB_PING_WAIT=200 LAB_DEADMAN_TICK=1 LAB_RESTORE_POLL=0 SETTLE=0
    export LAB_START_WAIT=600 LAB_DRM_WAIT=600 LAB_LAUNCH_WAIT=600 LAB_RESTORE_WAIT=5
    export TMPDIR="$BATS_TEST_TMPDIR" RUNNER_PID="$BATS_TEST_TMPDIR/runner.pid"
    export LAB_DEPLOY_STOP_SCRIPT="$DEV/svc/stop"
    export LAB_SMOKE="$FIX/lab-smoke" LAB_SNAPSHOT="$FIX/snapshot" HELIX_CLAIM="$FIX/helix-claim"
    export WGET_LOG="$BATS_TEST_TMPDIR/wget.log" MRSTATE="$BATS_TEST_TMPDIR/mrstate"
    # A fake app leaves its /proc entry only through its TERM trap, so the kill waits long
    # enough for any loaded machine to run it; a SIGKILL would leave the entry behind.
    export LAB_KILL_WAIT=600 LAB_SVC_TIMEOUT=600
    # Every deadline, the runner's and the device's, is read from this clock, which only the
    # test moves (clock_set, clock_advance): no timer races the machine's load.
    export LAB_FAKE_CLOCK_FILE="$BATS_TEST_TMPDIR/clock"
    echo 1000000 >"$LAB_FAKE_CLOCK_FILE"
    REAL_TAR=$(command -v tar) REAL_SLEEP=$(command -v sleep) REAL_SETSID=$(command -v setsid)
    export REAL_TAR REAL_SLEEP REAL_SETSID
    # A wait of a second or more takes a twentieth of one: every device-side wait counts
    # rounds, and every deadline is read from the test's clock.
    mock_command_script sleep 'case "$1" in 0|0.*) exec "$REAL_SLEEP" "$1" ;; *) exec "$REAL_SLEEP" 0.05 ;; esac'
    : >"$PIDS"; : >"$TURN"; : >"$SVC_LOG"; : >"$CLAIM_LOG"; : >"$SSH_LOG"
    mkdir -p "$FIX" "$PAY/stage/bin" "$PAY/stage/ui_xml" "$PAY/stage/config" "$PAY/stage/platform" \
        "$DEV/proc" "$DEV/tmp" "$DEV/dev/dri" "$DEV/svc" "$DEV/pd/config/helixscreen" \
        "$DEV$APP_INSTALL/bin" "$DEV$APP_INSTALL/config" "$DEV$APP_INSTALL/ui_xml"
    : >"$DEV/dev/dri/card0"

    # A HelixScreen stand-in, visible under $DEV/proc by its own pid until it is killed. Its
    # exe link comes last, so whoever waits for it finds the whole entry, DRM fd included.
    cat >"$FIX/fakeapp" <<'SH'
#!/bin/sh
P="$DEV/proc/$$"
mkdir -p "$P/fd"
printf '%s\0' "$1" >"$P/cmdline"
printf 'VmRSS:\t   12345 kB\n' >"$P/status"
[ -n "${FAKE_DRM_FD:-}" ] && ln -s /dev/dri/card0 "$P/fd/3"
ln -s "$1" "$P/exe"
echo $$ >>"$PIDS"
if [ -n "${FAKE_IGNORE_TERM:-}" ]; then trap '' TERM; else trap 'rm -rf "$P"; exit 0' TERM; fi
while :; do sleep 0.1; done
SH
    # The service: start runs the install's app, stop kills it. Each logs whether the DRM hold
    # was in place at the time.
    cat >"$DEV/svc/start" <<'SH'
#!/bin/sh
[ -n "${FAKE_INT_RUNNER_AT_START:-}" ] && kill -INT "$(cat "$RUNNER_PID")"
echo "start hold=$([ -e "$DEV/tmp/helix-lab.drmhold" ] && echo yes || echo no)" >>"$SVC_LOG"
[ -n "${FAKE_START_FAIL:-}" ] && exit 1
# FAKE_START_GHOST: the old app's /proc entry reappears and no app is launched.
if [ -n "${FAKE_START_GHOST:-}" ]; then
    old=$(cat "$DEV/svc.pid"); mkdir -p "$DEV/proc/$old"
    printf '%s\0' "$DEV$APP_INSTALL/bin/helix-screen" >"$DEV/proc/$old/cmdline"
    ln -sfn "$DEV$APP_INSTALL/bin/helix-screen" "$DEV/proc/$old/exe"
    exit 0
fi
if [ -n "${FAKE_START_FAIL_ONCE:-}" ] && [ ! -e "$DEV/start-failed-once" ]; then
    : >"$DEV/start-failed-once"; exit 1
fi
jq -r '."helix-screen".a' "$DB" >>"$BATS_TEST_TMPDIR/start-db.log"
cat "$DEV/var/lib/helixscreen/settings.json.backup" >>"$BATS_TEST_TMPDIR/start-backup.log" 2>/dev/null
sha256sum <"$DEV/pd/config/helixscreen/settings.json" >>"$BATS_TEST_TMPDIR/start-settings.log"
FAKE_DRM_FD=${FAKE_SVC_DRM-1} "$FIX/fakeapp" "$DEV$APP_INSTALL/bin/helix-screen" >/dev/null 2>&1 </dev/null &
i=0; while [ ! -e "$DEV/proc/$!/exe" ] && [ $i -lt 600 ]; do sleep 0.1; i=$((i + 1)); done
echo $! >"$DEV/svc.pid"
if [ -n "${FAKE_START_HANGS:-}" ] && [ -e "$DEV/started-once" ]; then
    echo $$ >>"$PIDS"; echo $$ >"$BATS_TEST_TMPDIR/start-hang.pid"; while :; do sleep 0.1; done
fi
: >"$DEV/started-once"
SH
    cat >"$DEV/svc/stop" <<'SH'
#!/bin/sh
if [ -n "${FAKE_STOP_HANGS:-}" ]; then echo $$ >>"$PIDS"; while :; do sleep 0.1; done; fi
# The real service's own stop writes its log and saves its settings.
if [ -n "${FAKE_STOP_LOGS:-}" ]; then
    mkdir -p "$DEV$APP_INSTALL/logs"; echo stopping >>"$DEV$APP_INSTALL/logs/launcher.log"
    echo '{"saved_at_stop":true}' >"$DEV/pd/config/helixscreen/settings.json"
fi
# FAKE_STOP_SLOW: a stop that goes on only once the test releases it, so the runner's bound
# always ends it first.
if [ -n "${FAKE_STOP_SLOW:-}" ]; then
    echo $$ >>"$PIDS"; echo $$ >"$BATS_TEST_TMPDIR/stop-slow.pid"
    until [ -e "$BATS_TEST_TMPDIR/release-stop" ]; do sleep 0.1; done
fi
# FAKE_STOP_DETACHED: the service manager stops the app on its own once this client, waiting
# on it, has been killed; with FAKE_STOP_HOLDS_APP, only once the test also releases it.
if [ -n "${FAKE_STOP_DETACHED:-}" ]; then
    echo "stop hold=no" >>"$SVC_LOG"
    "$REAL_SETSID" sh -c 'i=0; while kill -0 "$1" 2>/dev/null && [ $i -lt 600 ]; do "$REAL_SLEEP" 0.05; i=$((i + 1)); done
        while [ -n "$3" ] && [ ! -e "$3" ]; do "$REAL_SLEEP" 0.05; done
        kill "$2"' worker "$$" "$(cat "$DEV/svc.pid")" \
        "${FAKE_STOP_HOLDS_APP:+$BATS_TEST_TMPDIR/release-app}" >/dev/null 2>&1 </dev/null 3>&- &
    echo $! >>"$PIDS"; echo $! >"$BATS_TEST_TMPDIR/stop-worker.pid"
    echo $$ >>"$PIDS"
    [ -n "${FAKE_KILL_RUNNER_AT_STOP:-}" ] && kill -9 "$(cat "$RUNNER_PID")"
    [ -n "${FAKE_INT_RUNNER_AT_STOP:-}" ] && kill -INT "$(cat "$RUNNER_PID")"
    while :; do sleep 0.1; done
fi
echo "stop hold=$([ -e "$DEV/tmp/helix-lab.drmhold" ] && echo yes || echo no)" >>"$SVC_LOG"
p=$(cat "$DEV/svc.pid" 2>/dev/null)
[ -n "$p" ] && kill "$p"
i=0; while [ -e "$DEV/proc/$p" ] && [ $i -lt 600 ]; do sleep 0.1; i=$((i + 1)); done
# The runner and the printer-side call that is stopping the service both die here.
if [ -n "${FAKE_KILL_AT_STOP:-}" ]; then
    kill -9 "$(cat "$RUNNER_PID")"
    p=$$
    while [ "$p" -gt 1 ]; do
        if tr '\000' ' ' <"/proc/$p/cmdline" | grep -q stoparm; then kill -9 "$p"; break; fi
        p=$(sed 's/.*) //' "/proc/$p/stat" | awk '{ print $2 }')
    done
fi
SH
    chmod +x "$FIX/fakeapp" "$DEV/svc/start" "$DEV/svc/stop"

    # The install: config links point into printer_data the way an installer leaves them.
    printf '#!/bin/sh\necho "helix-screen 1.1.0-installed"\n' >"$DEV$APP_INSTALL/bin/helix-screen"
    chmod +x "$DEV$APP_INSTALL/bin/helix-screen"
    echo '<x/>' >"$DEV$APP_INSTALL/ui_xml/x.xml"
    echo '{}' >"$DEV$APP_INSTALL/config/printer_database.json"
    settings '[{"id":"temps","enabled":true}]'
    printf 'HELIX_LOG_LEVEL=info\nHELIX_REMOTE_CONTROL=0\n' >"$DEV/pd/config/helixscreen/helixscreen.env"
    ln -s /pd/config/helixscreen/settings.json "$DEV$APP_INSTALL/config/settings.json"
    ln -s /pd/config/helixscreen/helixscreen.env "$DEV$APP_INSTALL/config/helixscreen.env"

    # The payload: a dev-feature build of commit abc1234def, plus a watchdog and a hook file
    # the stage must not keep.
    cat >"$PAY/stage/bin/helix-screen" <<'SH'
#!/bin/sh
# built from abc1234def
case "$1" in
--version) echo "helix-screen 1.2.0-abc1234def" ;;
ctl) shift
    while [ $# -gt 0 ]; do case "$1" in --json) shift ;; -s) shift 2 ;; *) break ;; esac; done
    echo "ctl $*" >>"$CTL_LOG"
    case "$1" in
        ping) [ -n "${FAKE_NO_PING:-}" ] && exit 1; echo pong ;;
        screenshot) echo PNG >"$2" ;;
        *) echo '{}' ;;
    esac ;;
esac
SH
    cat >"$PAY/stage/bin/helix-launcher.sh" <<'SH'
#!/bin/sh
here=$(cd "$(dirname "$0")" && pwd)
env >"$here/../launch.env"
[ -n "${FAKE_STAGE_IGNORES_TERM:-}" ] && export FAKE_IGNORE_TERM=1
[ -n "${FAKE_STAGE_WRITES_REAL:-}" ] && echo '{"config_version":37}' >"$DEV/pd/config/helixscreen/settings.json"
# FAKE_STAGE_WRITES: device paths the staged app writes a file at.
for f in ${FAKE_STAGE_WRITES:-}; do mkdir -p "$(dirname "$DEV$f")"; echo staged >"$DEV$f"; done
[ -n "${FAKE_STAGE_WRITES_BACKUP:-}" ] && echo staged >"$DEV/var/lib/helixscreen/settings.json.backup"
# The app's log (FAKE_APP_LOG_BYTES of filler first) and a line of the launcher's own.
if [ -z "${FAKE_APP_NO_LOG:-}" ]; then
: >"$HELIX_LOG_FILE"
[ -n "${FAKE_APP_LOG_BYTES:-}" ] && { head -c "$FAKE_APP_LOG_BYTES" /dev/zero | tr '\000' x; echo; } >>"$HELIX_LOG_FILE"
echo "staged app log end" >>"$HELIX_LOG_FILE"
echo "launcher output" >&2
fi
exec "$FIX/fakeapp" "$here/helix-screen"
SH
    printf 'remote_control=yes\ndiag_uploads=no\n' >"$PAY/stage/bin/.build-features"
    echo lab-test >"$PAY/stage/bin/.lab-platform"
    printf '#!/bin/sh\n' >"$PAY/stage/bin/helix-splash"
    printf '#!/bin/sh\n' >"$PAY/stage/bin/helix-watchdog"
    printf 'platform_pre_start() { :; }\n' >"$PAY/stage/platform/hooks.sh"
    echo '<y/>' >"$PAY/stage/ui_xml/y.xml"
    echo '{}' >"$PAY/stage/config/printer_database.json"
    printf '#!/bin/sh\n' >"$PAY/stage/config/restore-user-config.sh"
    chmod +x "$PAY/stage/bin/"*
    make_payload

    budgets '.'
    echo '{"helix-screen":{"a":1,"b":2,"obj":{"x":1,"y":2},"a.b":1},"mainsail":{"general":{"printername":"rig"}}}' >"$DB"

    # The device is this machine: ssh runs its last argument here. A host naming down.invalid
    # is unreachable.
    # FAKE_CORRUPT_CAPTURE answers every config-backup copy with other bytes; FAKE_LAUNCHER_PID
    # reports that pid as the staged launcher's.
    mock_command_script ssh '
printf "ssh %s\n" "$*" >>"$SSH_LOG"
for a; do case "$a" in *down.invalid*) exit 255 ;; esac; done
for last; do :; done
export ON_DEVICE=1
case "$last" in
    *catfile*/var/lib/*) [ -n "${FAKE_CORRUPT_CAPTURE:-}" ] && { cat >/dev/null; echo corrupt; exit 0; } ;;
    *targets*) [ -n "${FAKE_TARGETS_SILENT:-}" ] && { cat >/dev/null; exit 0; } ;;
    *launch*) [ -n "${FAKE_LAUNCHER_PID:-}" ] && { sh -c "$last" 3>&- | sed "s/^LAUNCHER .*/LAUNCHER $FAKE_LAUNCHER_PID/"; exit 0; } ;;
esac
exec sh -c "$last" 3>&-'
    mock_command_script sshpass 'printf "sshpass SSHPASS=%s argv=%s\n" "$SSHPASS" "$*" >>"$SSH_LOG"; shift; exec "$@"'
    for c in make scp; do
        mock_command_script "$c" "echo \"$c \$*\" >>\"\$UNEXPECTED\"; exit 99"
    done
    mock_command_script chroot 'echo "chroot $*" >>"$UNEXPECTED"; exit 99'
    # FAKE_NO_SETSID: the device has no setsid (the runner keeps its own).
    mock_command_script setsid '[ -n "${ON_DEVICE:-}" ] && [ -n "${FAKE_NO_SETSID:-}" ] && exit 127; exec "$REAL_SETSID" "$@"'
    cat >"$FIX/helix-claim" <<'SH'
#!/bin/sh
echo "$*" >>"$CLAIM_LOG"
[ "$1" = take ] && exit "${FAKE_CLAIM_RC:-0}"
exit 0
SH
    cat >"$FIX/snapshot" <<'SH'
#!/bin/sh
for a; do [ "$a" = --diff ] && { echo "$*" >>"$BATS_TEST_TMPDIR/snapdiff.log"; exit "${FAKE_SNAP_DIFF_RC:-0}"; }; done
out=""
while [ $# -gt 2 ]; do [ "$1" = --out ] && out=$2; shift; done
mkdir -p "$out/snap-$2" && echo "$out/snap-$2"
SH
    cat >"$FIX/lab-smoke" <<'SH'
#!/bin/sh
out=""; bin=""
while [ $# -gt 0 ]; do case "$1" in --out) out=$2; shift 2 ;; --bin) bin=$2; shift 2 ;; *) shift ;; esac; done
mkdir -p "$out"; printf 'home\tPASS\t\n' >"$out/summary.tsv"
echo "walk bin=$bin" >>"$WALK_LOG"
[ -n "${FAKE_WALK_HOOK:-}" ] && eval "$FAKE_WALK_HOOK"
[ "${FAKE_WALK_RC:-0}" = 1 ] && echo "lab-smoke: FIRST FAILURE: home: boom" >&2
exit "${FAKE_WALK_RC:-0}"
SH
    chmod +x "$FIX/helix-claim" "$FIX/snapshot" "$FIX/lab-smoke"
    # Moonraker: print_stats from $FAKE_STATE or the sequence $STATES, the database from $DB
    # (FAKE_DB_STATUS answers every database read with that status), and the service API
    # running the fixture service.
    cat >"$BATS_TEST_TMPDIR/bin/curl" <<'SH'
#!/usr/bin/env bash
echo "curl $*" >>"$CURL_LOG"
[ -n "${ON_DEVICE:-}" ] && [ -n "${FAKE_DEVICE_NO_CURL:-}" ] && exit 127
[ "$1" = --version ] && exit 0
url=""; method=GET; ns=""; key=""; uid=""; out=""; wfmt=""
while [ $# -gt 0 ]; do
    case "$1" in
        -X) method=$2; shift 2 ;;
        -o) out=$2; shift 2 ;;
        -w) wfmt=$2; shift 2 ;;
        --data-urlencode) case "$2" in namespace=*) ns=${2#namespace=} ;; key=*) key=${2#key=} ;; uid=*) uid=${2#uid=} ;; esac; shift 2 ;;
        --data|--max-time|-H) shift 2 ;;
        http*) url=$1; shift ;;
        *) shift ;;
    esac
done
reply() { # <status> <body>
    if [ -n "$out" ]; then printf '%s' "$2" >"$out"; else printf '%s' "$2"; fi
    [ -n "$wfmt" ] && printf '%s' "$1"
    return 0
}
case "$url" in
*print_stats*)
    st=${FAKE_STATE:-standby}
    [ -s "$MRSTATE" ] && st=$(cat "$MRSTATE")
    if [ -n "${STATES:-}" ]; then
        echo x >>"$TURN"; n=$(wc -l <"$TURN")
        set -- $STATES
        while [ "$n" -gt 1 ] && [ $# -gt 1 ]; do shift; n=$((n - 1)); done
        st=$1
    fi
    [ -n "${FAKE_INT_AT_TURN:-}" ] && [ "$(wc -l <"$TURN")" -eq "$FAKE_INT_AT_TURN" ] &&
        kill -INT "$(cat "$RUNNER_PID")"
    [ "$st" = unreadable ] && exit 7
    printf '{"result": {"status": {"print_stats": {"state": "%s"}}}}' "$st" ;;
*enable_pin_tmc*)
    # FAKE_TMC_STATUS answers the PA latch query; FAKE_TMC_LATER only from its second ask on.
    st='{}'
    if [ -n "${FAKE_TMC_LATER:-}" ]; then
        echo x >>"$BATS_TEST_TMPDIR/tmc.asks"
        [ "$(wc -l <"$BATS_TEST_TMPDIR/tmc.asks")" -ge 2 ] && st=$FAKE_TMC_LATER
    elif [ -n "${FAKE_TMC_STATUS:-}" ]; then st=$FAKE_TMC_STATUS; fi
    printf '{"result": {"status": %s}}' "$st" ;;
*/server/webcams/list*)
    [ -n "${FAKE_NO_WEBCAM_API:-}" ] && { reply 404 '{"error":{}}'; exit 0; }
    reply 200 "$(jq -c '{result: {webcams: ([(.webcams // {}) | to_entries[] | .value + {uid: .key, source: "database"}]
        + [{uid: "conf1", name: "Conf", source: "config"}])}}' "$DB")" ;;
*/server/webcams/item*)
    case $method in
        POST) body=$(cat)
              jq --argjson b "$body" '(($b.uid // ("re-" + ($b.name // "x")))) as $u
                  | .webcams[$u] = ($b | del(.uid, .source))' "$DB" >"$DB.n" && mv "$DB.n" "$DB" ;;
        DELETE) jq --arg u "$uid" 'del(.webcams[$u]) | if .webcams == {} then del(.webcams) else . end' \
                    "$DB" >"$DB.n" && mv "$DB.n" "$DB" ;;
    esac ;;
*/machine/services/stop*) "$DEV/svc/stop" >/dev/null 2>&1 3>&- ;;
*/machine/services/start*) "$DEV/svc/start" >/dev/null 2>&1 3>&- ;;
*/server/database/item*)
    case $method in
        GET) [ -n "${FAKE_DB_STATUS:-}" ] && { reply "$FAKE_DB_STATUS" '{"error":{}}'; exit 0; }
             # Another client writes FAKE_DB_MUTATION when namespace FAKE_DB_MUTATE_NS is read
             # for the FAKE_DB_MUTATE_AT-th time.
             if [ -n "${FAKE_DB_MUTATE_NS:-}" ] && [ "$ns" = "$FAKE_DB_MUTATE_NS" ]; then
                 echo x >>"$DB.reads"
                 [ "$(wc -l <"$DB.reads")" -eq "$FAKE_DB_MUTATE_AT" ] &&
                     jq "$FAKE_DB_MUTATION" "$DB" >"$DB.n" && mv "$DB.n" "$DB"
             fi
             v=$(jq -c --arg ns "$ns" --arg k "$key" '.[$ns] // null | if $k == "" or . == null then . else getpath($k | split(".")) end' "$DB")
             if [ "$v" = null ]; then reply 404 '{"error":{"code":404}}'; else reply 200 "{\"result\":{\"value\":$v}}"; fi ;;
        POST) body=$(cat); [ -n "${FAKE_DB_IGNORE_POST:-}" ] && exit 0
              jq --argjson b "$body" 'setpath([$b.namespace] + ($b.key | split(".")); $b.value)' "$DB" >"$DB.n" && mv "$DB.n" "$DB" ;;
        DELETE) jq --arg ns "$ns" --arg k "$key" 'delpaths([[$ns] + ($k | split("."))]) | if .[$ns] == {} then del(.[$ns]) else . end' \
                    "$DB" >"$DB.n" && mv "$DB.n" "$DB" ;;
    esac ;;
*) exit 7 ;;
esac
SH
    chmod +x "$BATS_TEST_TMPDIR/bin/curl"
    # wget: --help names --post-data unless FAKE_WGET_NO_POST; the service API and print_stats.
    cat >"$BATS_TEST_TMPDIR/bin/wget" <<'SH'
#!/usr/bin/env bash
echo "wget $*" >>"$WGET_LOG"
[ "$1" = --help ] && { echo "Usage: wget [-q] [-O FILE]${FAKE_WGET_NO_POST:+}${FAKE_WGET_NO_POST:- [--post-data STR]} URL"; exit 0; }
for last; do :; done
case "$last" in
    */machine/services/stop*) "$DEV/svc/stop" >/dev/null 2>&1 3>&- ;;
    */machine/services/start*) "$DEV/svc/start" >/dev/null 2>&1 3>&- ;;
    *print_stats*) st=${FAKE_STATE:-standby}; [ -s "$MRSTATE" ] && st=$(cat "$MRSTATE")
                   printf '{"result": {"status": {"print_stats": {"state": "%s"}}}}' "$st" ;;
    *) exit 1 ;;
esac
SH
    chmod +x "$BATS_TEST_TMPDIR/bin/wget"

    "$DEV/svc/start" 3>&-
    : >"$SVC_LOG"
}

teardown() {
    rm -f "$DEV/helix-lab/.armed" "$DEV/tmp/helix-lab.drmhold"
    local p
    for p in $(cat "$PIDS" 2>/dev/null); do kill -9 "$p" 2>/dev/null || true; done
}

settings() { # <home layout widgets JSON>
    printf '{"config_version":35,"printers":{"default":{"moonraker_host":"rig.invalid"}},"home_layout":{"widgets":%s}}\n' "$1" \
        >"$DEV/pd/config/helixscreen/settings.json"
}

make_payload() {
    "$REAL_TAR" -cf "$PAY/lab-test.tar" -C "$PAY/stage" bin ui_xml config platform
}

# budgets <jq filter>: one lab row, "rig", edited by the filter.
budgets() {
    jq -n --arg dev "$DEV" "{devices: [{name: \"rig\", ssh: \"root@rig.invalid\",
        service_stop: (\$dev + \"/svc/stop\"), service_start: (\$dev + \"/svc/start\"),
        lab: {platform: \"lab-test\", install_dir: \"/opt/helix\", stage_dir: \"/helix-lab\",
              moonraker: \"http://rig.invalid:7125\"}}]} | $1" >"$BUDGETS"
}

# Every run is bounded, so a test whose event never comes fails instead of hanging; the KILL
# after it reaches a runner whose restore defers TERM.
farm() { run timeout -k 10 900 "$FARM" --out "$OUT" --payload-dir "$PAY" "$@" abc1234def; }

clock_now() { cat "$LAB_FAKE_CLOCK_FILE"; }
clock_set() { echo "$1" >"$LAB_FAKE_CLOCK_FILE.n" && mv "$LAB_FAKE_CLOCK_FILE.n" "$LAB_FAKE_CLOCK_FILE"; }
clock_advance() { clock_set $(( $(clock_now) + $1 )); }

# wait_until <command...>: polls for an event, up to 120 s.
wait_until() {
    for _ in $(seq 1 1200); do "$@" && return 0; "$REAL_SLEEP" 0.1; done
    return 1
}

# advance_until <command...>: moves the clock past every deadline until the command holds. Each
# round moves it again, so a kick that lands after a move cannot hold the dead-man off.
advance_until() {
    for _ in $(seq 1 240); do
        clock_advance 1000
        for _ in 1 2 3 4 5; do "$@" && return 0; "$REAL_SLEEP" 0.1; done
    done
    return 1
}

# The dead-man deadline in the stage, as the test's clock plus <seconds>.
armed_at() { [ "$(cat "$DEV/helix-lab/.armed" 2>/dev/null)" = $(( $(clock_now) + $1 )) ]; }

# Every path, link and checksum of the install and printer_data.
device_tree() {
    (cd "$DEV" && find opt pd | sort | while IFS= read -r p; do
        if [ -L "$p" ]; then echo "L $p $(readlink "$p")"
        elif [ -f "$p" ]; then echo "F $p $(sha256sum <"$p")"
        else echo "D $p"; fi
    done)
}

service_running() { [ -n "$(cat "$DEV/svc.pid" 2>/dev/null)" ] && [ -e "$DEV/proc/$(cat "$DEV/svc.pid")/exe" ]; }

@test "an unreachable device is skipped before any claim, and alone it exits 3" {
    budgets '.devices[0].ssh = "root@down.invalid"'
    farm
    [ "$status" -eq 3 ]
    contains "SKIPPED	unreachable over ssh" "$output"
    [ ! -s "$CLAIM_LOG" ]
    [ ! -s "$SVC_LOG" ]
}

@test "printing, paused or an unreadable state before the claim skips the device, service untouched" {
    for state in printing paused unreadable; do
        : >"$CLAIM_LOG"
        FAKE_STATE=$state farm
        [ "$status" -eq 3 ]
        contains "printer not idle" "$output"
        [ ! -s "$CLAIM_LOG" ]
        [ ! -s "$SVC_LOG" ]
        service_running
    done
}

@test "a claim held by another session skips the device and never stops it" {
    FAKE_CLAIM_RC=1 farm
    [ "$status" -eq 3 ]
    contains "claimed by another session" "$output"
    [ ! -s "$SVC_LOG" ]
    refute_grep "release" "$CLAIM_LOG"
}

@test "a print that starts between the inventory and the stop skips, never stops, removes the stage" {
    STATES="standby printing" farm
    [ "$status" -eq 3 ]
    contains "not idle before the stop" "$output"
    [ ! -s "$SVC_LOG" ]
    [ ! -e "$DEV/helix-lab" ]
    grep -q "release-if-owned-by" "$CLAIM_LOG"
}

@test "an app running from outside the row's install dir is skipped untouched" {
    budgets '.devices[0].lab.install_dir = "/opt/other"'
    farm
    [ "$status" -eq 3 ]
    contains "not the row's install_dir /opt/other" "$output"
    [ ! -s "$SVC_LOG" ]
    [ ! -e "$DEV/helix-lab" ]
}

@test "a full pass leaves the install, both link targets and the links byte-identical, and removes the stage" {
    before=$(device_tree)
    farm
    [ "$status" -eq 0 ]
    contains "PASS	every screen passed	helix-screen 1.1.0-installed	abc1234def	-	dev-feature build" "$output"
    [ "$(device_tree)" = "$before" ]
    [ ! -e "$DEV/helix-lab" ]
    grep -q -- "--diff-files paths.txt components_ls.txt gcodes_ls.txt backups.txt units.txt checksums.txt --diff" "$BATS_TEST_TMPDIR/snapdiff.log"
    [ "$(cat "$SVC_LOG")" = "$(printf 'stop hold=no\nstart hold=no')" ]
    service_running
    tail -n 1 "$CLAIM_LOG" | grep -q "^release-if-owned-by [0-9]* device:rig$"
    [ -s "$OUT/rig/before/manifest.txt" ]
    cmp "$OUT/rig/before/manifest.txt" "$OUT/rig/after/manifest.txt"
}

@test "the stage env carries remote control and the lab socket, the stage drops watchdog and hooks, the real env is never written" {
    env_file="$DEV/pd/config/helixscreen/helixscreen.env"
    sum=$(sha256sum <"$env_file"); mtime=$(stat_mtime "$env_file")
    sleep 1
    printf '%s\n' '{"config_version":35,"printers":{"default":{"moonraker_host":"rig.invalid","timelapse":{"pending_mode_restore":"x"},' \
        '"runout_other_head":{"pending_restore":"T1"},' \
        '"leds":{"led_on_at_start":true,"auto_state":{"enabled":true}}}},' \
        '"update":{"auto_mode":2},"home_layout":{"widgets":[{"id":"temps","enabled":true}]}}' \
        >"$DEV/pd/config/helixscreen/settings.json"
    echo '{"printers":{"default":{"backend_index":0}}}' >"$DEV/pd/config/helixscreen/pending_remap.json"
    ln -s /pd/config/helixscreen/pending_remap.json "$DEV$APP_INSTALL/config/pending_remap.json"
    FAKE_WALK_HOOK='cp -R "$DEV/helix-lab" "$BATS_TEST_TMPDIR/seen"' farm
    [ "$status" -eq 0 ]
    seen="$BATS_TEST_TMPDIR/seen"
    grep -qx "HELIX_REMOTE_CONTROL=1" "$seen/config/helixscreen.env"
    grep -qx "HELIX_REMOTE_SOCKET=/tmp/helix-lab.sock" "$seen/config/helixscreen.env"
    refute_grep "HELIX_REMOTE_CONTROL=0" "$seen/config/helixscreen.env"
    grep -qx "HELIX_LOG_LEVEL=info" "$seen/config/helixscreen.env"
    grep -q '"temps"' "$seen/config/settings.json"
    [ ! -L "$seen/config/settings.json" ]
    [ ! -e "$seen/bin/helix-watchdog" ]
    [ ! -e "$seen/platform/hooks.sh" ]
    grep -qx "HELIX_DISABLE_AUTO_UPDATES=1" "$seen/launch.env"
    grep -qx "HELIX_NO_SPLASH=1" "$seen/launch.env"
    grep -qx "HELIX_DIAGNOSTIC_UPLOADS=0" "$seen/config/helixscreen.env"
    grep -qx "HOME=$DEV/helix-lab/home" "$seen/launch.env"
    grep -qx "HELIX_CONFIG_DIR=$DEV/helix-lab/config" "$seen/launch.env"
    grep -qx "HELIX_DATA_DIR=$DEV/helix-lab" "$seen/launch.env"
    grep -qx "HELIX_SERVICE_RESTARTS=1" "$seen/launch.env"
    [ ! -e "$seen/config/restore-user-config.sh" ]
    grep -qx "HELIX_TMP_DIR=$DEV/helix-lab/tmp" "$seen/launch.env"
    # Telemetry off, and the one-shot z-offset command recorded as sent, in the stage's copy only.
    jq -e '.telemetry_enabled == false and .printers.default.zoffset_persistence_enable_sent == true' \
        "$seen/config/settings.json"
    # No startup action that sends G-code or a Moonraker write unasked: no timelapse restore,
    # no LED power-on or auto-state, no owed tool-map replay, no self-update.
    jq -e '(.printers.default.timelapse | has("pending_mode_restore") | not)
        and (.printers.default.runout_other_head | has("pending_restore") | not)
        and .tour.completed == true
        and .printers.default.leds.led_on_at_start == false
        and .printers.default.leds.auto_state.enabled == false and .update.auto_mode == 0' \
        "$seen/config/settings.json"
    [ "$(cat "$seen/config/pending_remap.json")" = "{}" ]
    jq -e 'has("telemetry_enabled") | not' "$DEV/pd/config/helixscreen/settings.json"
    [ "$(sha256sum <"$env_file")" = "$sum" ]
    [ "$(stat_mtime "$env_file")" = "$mtime" ]
}

@test "lab-smoke's exits map to PASS, FAIL, NOT-A-PASS, SKIPPED and the matching exit code" {
    for pair in 0:PASS:0 1:FAIL:1 2:NOT-A-PASS:2 3:SKIPPED:3 4:NOT-A-PASS:2 64:NOT-A-PASS:2; do
        IFS=: read -r rc verdict code <<<"$pair"
        rm -rf "$OUT"
        FAKE_WALK_RC=$rc farm
        [ "$status" -eq "$code" ] || fail "walk $rc: exit $status, want $code"
        contains "	rig	$verdict	" "$output"
        service_running
    done
}

@test "a failed stage upload never stops the service and exits 2" {
    mock_command_script tar '[ -n "${FAKE_DEVICE_TAR_FAIL:-}" ] && [ "$1" = -xf ] && { cat >/dev/null; exit 1; }; exec "$REAL_TAR" "$@"'
    FAKE_DEVICE_TAR_FAIL=1 farm
    [ "$status" -eq 2 ]
    contains "NOT-A-PASS	payload upload failed" "$output"
    [ ! -s "$SVC_LOG" ]
    [ ! -e "$DEV/helix-lab" ]
}

@test "a staged app that never answers ping is restored at once, NOT-A-PASS" {
    FAKE_NO_PING=1 LAB_PING_WAIT=2 farm
    [ "$status" -eq 2 ]
    contains "never answered ping" "$output"
    [ ! -s "$WALK_LOG" ]
    grep -q "^start" "$SVC_LOG"
    service_running
    [ ! -e "$DEV/helix-lab" ]
}

@test "busy at restore time waits for idle, then restores" {
    STATES="standby standby standby printing printing standby" LAB_RESTORE_POLL=1 LAB_RESTORE_WAIT=30 farm
    [ "$status" -eq 0 ]
    contains "PASS" "$output"
    [ "$(wc -l <"$TURN")" -ge 6 ]
    service_running
    [ ! -e "$DEV/helix-lab" ]
}

@test "busy past LAB_RESTORE_WAIT is RESTORE-PENDING: staged app left running, claim kept, exit 5" {
    STATES="standby standby standby printing" LAB_RESTORE_WAIT=0 farm
    [ "$status" -eq 5 ]
    [ "$(grep -c "RESTORE-PENDING" <<<"$output")" -eq 1 ]
    lacks "	rig	PASS	" "$output"
    [ ! -s "$SVC_LOG" ] || refute_grep "^start" "$SVC_LOG"
    [ -e "$DEV/helix-lab/bin/helix-screen" ]
    tail -n 1 "$CLAIM_LOG" | grep -q "^take device:rig lab-smoke --note RESTORE PENDING"
    [ -s "$LAB_STATE/quarantine/rig" ]
}

@test "a service that will not start is RESTORE FAILED: claim kept, quarantined, exit 5, next run skips" {
    FAKE_START_FAIL=1 LAB_START_WAIT=3 farm
    [ "$status" -eq 5 ]
    contains "RESTORE FAILED on rig (root@rig.invalid)" "$output"
    contains "service start: START none" "$output"
    contains "service stopped; staged app gone; stage dir present" "$output"
    [ -e "$DEV/helix-lab/.armed" ]
    tail -n 1 "$CLAIM_LOG" | grep -q "^take device:rig lab-smoke --note RESTORE FAILED"
    grep -q "RESTORE FAILED" "$LAB_STATE/quarantine/rig"

    : >"$CLAIM_LOG"
    farm
    [ "$status" -eq 3 ]
    contains "SKIPPED	quarantined: " "$output"
    [ ! -s "$CLAIM_LOG" ]
}

@test "an install file that changed during the run is RESTORE FAILED" {
    FAKE_WALK_HOOK='echo changed >"$DEV$APP_INSTALL/ui_xml/x.xml"' farm
    [ "$status" -eq 5 ]
    contains "install manifest differs" "$output"
    [ -s "$LAB_STATE/quarantine/rig" ]
}

@test "Moonraker database keys the staged app changed or added are put back, and the final read matches" {
    before=$(jq -S . "$DB")
    FAKE_WALK_HOOK='jq ".\"helix-screen\".a = 5 | .\"helix-screen\".c = 3 | .lane_data = {x: 1}
        | .mainsail.general.printername = \"lab\" | .mainsail.general.theme = \"dark\"
        | .\"helix-screen\".obj.x = 9 | .helixscreen = {theme: \"t\"} | .webcams = {cam: {name: \"HelixScreen Screen\"}}" \
        "$DB" >"$DB.n" && mv "$DB.n" "$DB"' farm
    [ "$status" -eq 0 ]
    # The app's own name key goes back; a Mainsail key the app never writes is not touched.
    [ "$(jq -S 'del(.mainsail.general.theme)' "$DB")" = "$before" ]
    # Inside an object only the sub-key that changed is written back.
    grep -qx "POST helix-screen obj.x" "$OUT/rig/after/db-restore.log"
    refute_grep "obj.y\|obj$" "$OUT/rig/after/db-restore.log"
    grep -qx "DELETE helixscreen theme" "$OUT/rig/after/db-restore.log"
    grep -qx "DELETE webcams cam" "$OUT/rig/after/db-restore.log"
    grep -q -- "-X DELETE --get --data-urlencode uid=cam .*/server/webcams/item" "$CURL_LOG"
    refute_grep "namespace=webcams" <(grep -- "-X \(POST\|DELETE\)" "$CURL_LOG")
    [ "$(jq -r .mainsail.general.theme "$DB")" = dark ]
    grep -qx "POST helix-screen a" "$OUT/rig/after/db-restore.log"
    grep -qx "POST mainsail general.printername" "$OUT/rig/after/db-restore.log"
    grep -qx "DELETE helix-screen c" "$OUT/rig/after/db-restore.log"
    grep -qx "DELETE lane_data x" "$OUT/rig/after/db-restore.log"
    refute_grep "mainsail general.theme" "$OUT/rig/after/db-restore.log"
}

@test "a camera widget on a camera-forbidden device's layout skips it before the stop" {
    budgets '.devices[0].lab.camera_forbidden = true'
    settings '[{"id":"temps","enabled":true},{"id":"camera","enabled":true}]'
    farm
    [ "$status" -eq 3 ]
    contains "SKIPPED	camera on layout" "$output"
    [ ! -s "$SVC_LOG" ]
}

@test "the DRM hold starts before the stop and ends only once the restored app holds the device" {
    budgets '.devices[0].lab.drm_hold = "/dev/dri/card0"'
    farm
    [ "$status" -eq 0 ]
    [ "$(cat "$SVC_LOG")" = "$(printf 'stop hold=yes\nstart hold=yes')" ]
    [ ! -e "$DEV/tmp/helix-lab.drmhold" ]
    lacks "did not open /dev/dri/card0" "$output"

    rm -rf "$OUT"
    FAKE_SVC_DRM= LAB_DRM_WAIT=3 farm
    contains "did not open /dev/dri/card0" "$output"
    [ ! -e "$DEV/tmp/helix-lab.drmhold" ]
}

@test "a row naming password_env uses sshpass only when the variable is set; unset is NOT-A-PASS" {
    budgets '.devices[0].password_env = "RIG_PASSWORD"'
    farm
    [ "$status" -eq 2 ]
    contains "NOT-A-PASS	password_env RIG_PASSWORD is not set" "$output"
    [ ! -s "$SSH_LOG" ]

    rm -rf "$OUT"
    # The password travels in the environment only, never on a command line.
    mock_command_script env 'echo "$*" >>"$BATS_TEST_TMPDIR/env.log"; exec /usr/bin/env "$@"'
    RIG_PASSWORD=hunter2 farm
    [ "$status" -eq 0 ]
    grep -q "sshpass SSHPASS=hunter2" "$SSH_LOG"
    refute_grep "argv=.*hunter2" "$SSH_LOG"
    [ ! -e "$BATS_TEST_TMPDIR/env.log" ] || refute_grep "hunter2" "$BATS_TEST_TMPDIR/env.log"
    refute_grep "BatchMode=yes" "$SSH_LOG"
}

@test "exit precedence: pass+skip 0, fail+skip 1, a restore failure 5, all skipped 3" {
    budgets '.devices += [.devices[0] | .name = "gone" | .ssh = "root@down.invalid"]'
    farm
    [ "$status" -eq 0 ]
    rm -rf "$OUT"; FAKE_WALK_RC=1 farm
    [ "$status" -eq 1 ]
    rm -rf "$OUT"; FAKE_WALK_RC=1 FAKE_START_FAIL=1 farm
    [ "$status" -eq 5 ]
    rm -rf "$OUT" "$LAB_STATE"; FAKE_STATE=printing farm
    [ "$status" -eq 3 ]
}

@test "the ctl wrapper quotes for the remote shell, runs in the row's chroot, and fetches the screenshot" {
    budgets '.devices[0].lab.chroot = "/cr"'
    mock_command_script ssh '
for last; do :; done
printf "%s\n" "$last" >>"$SSH_LOG"
case "$last" in cat*) echo PNG ;; esac'
    run "$FARM" --ctl-for rig ctl --json -s /tmp/helix-lab.sock screenshot "$BATS_TEST_TMPDIR/shot one.png" --stable
    [ "$status" -eq 0 ]
    [ "$(sed -n 1p "$SSH_LOG")" = "chroot '$DEV/cr' '/helix-lab/bin/helix-screen' ctl '--json' '-s' '/tmp/helix-lab.sock' 'screenshot' '/helix-lab/shots/shot one.png' '--stable'" ]
    [ "$(sed -n 2p "$SSH_LOG")" = "cat '$DEV/cr/helix-lab/shots/shot one.png'" ]
    [ "$(cat "$BATS_TEST_TMPDIR/shot one.png")" = PNG ]

    : >"$SSH_LOG"
    run "$FARM" --ctl-for rig ctl text "it's"
    [ "$(cat "$SSH_LOG")" = "chroot '$DEV/cr' '/helix-lab/bin/helix-screen' ctl 'text' 'it'\''s'" ]
}

@test "a payload not built from the commit, or without the ctl server, exits 2 before any ssh" {
    run "$FARM" --out "$OUT" --payload-dir "$PAY" 0000000aaa
    [ "$status" -eq 2 ]
    contains "was not built from 0000000aaa" "$output"

    printf 'remote_control=no\n' >"$PAY/stage/bin/.build-features"
    make_payload
    farm
    [ "$status" -eq 2 ]
    contains "not a dev-feature build" "$output"
    [ ! -s "$SSH_LOG" ]
}

@test "a dry run checks, inventories and plans, then releases with nothing staged or stopped" {
    farm --dry-run
    [ "$status" -eq 0 ]
    contains "rig plan: stage $PAY/lab-test.tar" "$output"
    contains "PLANNED" "$output"
    [ ! -s "$SVC_LOG" ]
    [ ! -e "$DEV/helix-lab" ]
    refute_grep "tar -xf" "$SSH_LOG"
    grep -q "^take device:rig" "$CLAIM_LOG"
    grep -q "^release-if-owned-by" "$CLAIM_LOG"
}

@test "the dead-man timer brings the service back when the runner dies mid-walk" {
    LAB_DEADMAN=2 FAKE_WALK_HOOK='kill -9 "$PPID"; sleep 1' farm
    # The deadline has not passed on the test's clock: nothing has started the service yet.
    refute service_running
    advance_until service_running
    grep -q "^start" "$SVC_LOG"
    [ ! -e "$DEV/helix-lab/.armed" ]
    [ -z "$(ls "$DEV/proc" | while read -r p; do readlink "$DEV/proc/$p/exe"; done | grep "/helix-lab/bin/")" ]
}

@test "perf-farm-check skips a lab-only row that has no idle budget" {
    jq '.devices += [{name: "perfrig", ssh: "root@perf.invalid", binary: "/x/bin/helix-screen",
        service_stop: "true", service_start: "true", idle_budget_pct: 10}]' "$BUDGETS" >"$BUDGETS.n"
    mv "$BUDGETS.n" "$BUDGETS"
    mock_command_script ssh '
for last; do :; done
case "$last" in true) exit 0 ;; esac
cat >/dev/null
echo "RESULT MEASURED hz=100 idle= 3.6 3.5 print= printoff= (no mock in this build)"
echo "RESTORED ok"'
    run "$BATS_TEST_DIRNAME/../../scripts/perf-farm-check.sh"
    [ "$status" -eq 0 ]
    contains "perfrig ok" "$output"
    lacks "rig " "${output//perfrig/}"
}

# Runs the farm with its pid in $RUNNER_PID, so a fixture can signal it.
farm_pid() {
    run timeout -k 10 900 sh -c 'echo $$ >"$RUNNER_PID"; exec "$0" "$@"' "$FARM" --out "$OUT" --payload-dir "$PAY" "$@" abc1234def
}

# kick_watchers <remote script> <n>: exactly <n> watchers started by a kick of that script run.
kick_watchers() {
    local n=0 c
    # One grep narrows the host's processes to the few naming the script.
    for c in $(grep -lsaF -- "$1" /proc/[0-9]*/cmdline 2>/dev/null); do
        case "$(tr '\000' ' ' <"$c" 2>/dev/null)" in "sh $1 kick "*) n=$((n + 1)) ;; esac
    done
    [ "$n" -eq "$2" ]
}

# A service app other than <pid> runs.
new_service_running() { [ "$(cat "$DEV/svc.pid")" != "$1" ] && service_running; }

@test "a stage holding the plugin's install.sh is refused before the service stops" {
    mkdir -p "$PAY/stage/moonraker-plugin"
    printf '#!/bin/sh\n' >"$PAY/stage/moonraker-plugin/install.sh"
    "$REAL_TAR" -cf "$PAY/lab-test.tar" -C "$PAY/stage" bin ui_xml config platform moonraker-plugin
    farm
    [ "$status" -eq 2 ]
    contains "would relink Moonraker's plugin" "$output"
    [ ! -s "$SVC_LOG" ]
    [ ! -e "$DEV/helix-lab" ]
}

@test "stop_via moonraker-service stops and starts through Moonraker on the device" {
    budgets '.devices[0].lab.stop_via = "moonraker-service" | del(.devices[0].service_stop, .devices[0].service_start)'
    farm
    [ "$status" -eq 0 ]
    grep -q "127.0.0.1:7125/machine/services/stop?service=helixscreen" "$CURL_LOG"
    grep -q "127.0.0.1:7125/machine/services/start?service=helixscreen" "$CURL_LOG"
    [ "$(grep -c '^start' "$SVC_LOG")" -eq 1 ]
    service_running
}

@test "with stop_via moonraker-service the dead-man timer starts the service through Moonraker" {
    budgets '.devices[0].lab.stop_via = "moonraker-service" | del(.devices[0].service_stop, .devices[0].service_start)'
    LAB_DEADMAN=2 FAKE_WALK_HOOK='kill -9 "$PPID"; sleep 1' farm
    advance_until service_running
    grep -q "127.0.0.1:7125/machine/services/start" "$CURL_LOG"
}

@test "stop_via deploy-stop-app runs the stop script on the device and the row's start" {
    budgets '.devices[0].lab.stop_via = "deploy-stop-app" | .devices[0].lab.service_start = .devices[0].service_start | del(.devices[0].service_stop)'
    farm
    [ "$status" -eq 0 ]
    [ "$(cat "$SVC_LOG")" = "$(printf 'stop hold=no\nstart hold=no')" ]
    service_running
}

@test "the dead-man timer is armed before the stop: a runner and call killed at the stop still get the service back" {
    LAB_DEADMAN=2 FAKE_KILL_AT_STOP=1 farm_pid
    [ "$status" -eq 137 ]
    advance_until service_running
    [ "$(grep -c '^start' "$SVC_LOG")" -eq 1 ]
}

@test "INT during the restore waits for the restore to finish, then exits 130" {
    FAKE_INT_RUNNER_AT_START=1 farm_pid
    [ "$status" -eq 130 ]
    contains "	rig	PASS	" "$output"
    [ "$(grep -c '^start' "$SVC_LOG")" -eq 1 ]
    service_running
    [ ! -e "$DEV/helix-lab" ]
}

@test "a database answer other than 200 or 404 is unreadable: skipped before the stop" {
    FAKE_DB_STATUS=500 farm
    [ "$status" -eq 3 ]
    contains "Moonraker database or install manifest unreadable" "$output"
    [ ! -s "$SVC_LOG" ]
    [ ! -e "$DEV/helix-lab" ]
}

@test "a stage_dir that is /, the install, around it, inside it or not named helix-lab is refused" {
    for stage in / /opt/helix /opt /opt/helix/helix-lab /opt/lab; do
        budgets ".devices[0].lab.stage_dir = \"$stage\""
        : >"$SSH_LOG"
        farm
        [ "$status" -eq 2 ] || fail "stage $stage: exit $status"
        contains "stage_dir $stage" "$output"
        [ ! -s "$SSH_LOG" ]
    done
}

@test "with camera_forbidden, a minted camera:N widget or unreadable settings skip the device" {
    budgets '.devices[0].lab.camera_forbidden = true'
    settings '[{"id":"camera:3","enabled":true}]'
    farm
    [ "$status" -eq 3 ]
    contains "SKIPPED	camera on layout" "$output"

    echo 'not json' >"$DEV/pd/config/helixscreen/settings.json"
    farm
    [ "$status" -eq 3 ]
    contains "camera rule: settings.json unreadable" "$output"
    [ ! -s "$SVC_LOG" ]

    # A camera widget switched off is no camera.
    settings '[{"id":"camera:3","enabled":false}]'
    farm
    [ "$status" -eq 0 ]
}

@test "a stage with no settings.json to copy is not a pass and never stops the service" {
    : >"$DEV/pd/config/helixscreen/settings.json"
    farm
    [ "$status" -eq 2 ]
    contains "no settings.json to copy" "$output"
    [ ! -s "$SVC_LOG" ]
    [ ! -e "$DEV/helix-lab" ]
}

@test "a payload packed for another platform exits 2 before any ssh" {
    echo cc1 >"$PAY/stage/bin/.lab-platform"
    make_payload
    farm
    [ "$status" -eq 2 ]
    contains "was not packed for lab-test" "$output"
    [ ! -s "$SSH_LOG" ]
}

@test "rows in the local overlay join the tracked ones" {
    jq '{devices: [.devices[0] | .name = "extra"]}' "$BUDGETS" >"${BUDGETS%.json}.local.json"
    farm --devices extra
    [ "$status" -eq 0 ]
    contains "	extra	PASS	" "$output"
    [ -z "$(find "$BATS_TEST_TMPDIR" -maxdepth 1 -name 'farm-budgets.*')" ]
}

@test "a config backup the staged app rewrote is written back before the service starts" {
    mkdir -p "$DEV/var/lib/helixscreen"
    echo original >"$DEV/var/lib/helixscreen/settings.json.backup"
    FAKE_STAGE_WRITES_BACKUP=1 farm
    [ "$status" -eq 0 ]
    [ "$(cat "$DEV/var/lib/helixscreen/settings.json.backup")" = original ]
    grep -qx "restored /var/lib/helixscreen/settings.json.backup" "$OUT/rig/after/backups-restore.log"
}

@test "a config backup copy that does not match its checksum skips the device before the stop" {
    mkdir -p "$DEV/var/lib/helixscreen"
    echo original >"$DEV/var/lib/helixscreen/settings.json.backup"
    FAKE_CORRUPT_CAPTURE=1 farm
    [ "$status" -eq 3 ]
    contains "config backup /var/lib/helixscreen/settings.json.backup: the copy does not match its checksum" "$output"
    [ ! -s "$SVC_LOG" ]
    [ ! -e "$DEV/helix-lab" ]
    [ "$(cat "$DEV/var/lib/helixscreen/settings.json.backup")" = original ]
}

@test "the dead-man timer waits while the printer prints, then brings the service back" {
    LAB_DEADMAN=3 LAB_DEADMAN_DEFER=7 FAKE_WALK_HOOK='echo printing >"$MRSTATE"; kill -9 "$PPID"' farm
    # Past the deadline the dead-man finds the print and moves its deadline LAB_DEADMAN_DEFER on.
    advance_until armed_at 7
    refute service_running
    [ -n "$(ls "$DEV/proc")" ]
    # The device asks its own Moonraker, not the LAN address the runner uses.
    grep -q "127.0.0.1:7125/printer/objects/query" "$CURL_LOG"
    echo standby >"$MRSTATE"
    advance_until service_running
}

@test "a signal while the restore waits for a print ends the wait: RESTORE-PENDING, exit 5" {
    # The test's clock stands still, so LAB_RESTORE_WAIT never runs out: only the signal ends it.
    STATES="standby standby standby printing" FAKE_INT_AT_TURN=5 LAB_RESTORE_WAIT=30 LAB_RESTORE_POLL=1 farm_pid
    [ "$status" -eq 5 ]
    contains "RESTORE-PENDING" "$output"
    contains "(interrupted)" "$output"
    [ -s "$LAB_STATE/quarantine/rig" ]
    [ -e "$DEV/helix-lab/.armed" ]
}

@test "a stop that never returns and whose app never exits is RESTORE-FAILED, stage and dead-man kept" {
    FAKE_STOP_HANGS=1 LAB_SVC_TIMEOUT=2 LAB_STOP_DRAIN=2 farm
    [ "$status" -eq 5 ]
    contains "the service stop timed out and its app did not exit" "$output"
    service_running
    [ -e "$DEV/helix-lab/.armed" ]
}

@test "stop_via moonraker-service is refused before the stop when the device has no way to POST" {
    budgets '.devices[0].lab.stop_via = "moonraker-service" | del(.devices[0].service_stop, .devices[0].service_start)'
    FAKE_DEVICE_NO_CURL=1 FAKE_WGET_NO_POST=1 farm
    [ "$status" -eq 2 ]
    contains "no curl, and no wget with --post-data" "$output"
    [ ! -s "$SVC_LOG" ]
    [ ! -e "$DEV/helix-lab" ]
}

@test "stop_via moonraker-service falls back to wget where the device has no curl" {
    budgets '.devices[0].lab.stop_via = "moonraker-service" | del(.devices[0].service_stop, .devices[0].service_start)'
    FAKE_DEVICE_NO_CURL=1 farm
    [ "$status" -eq 0 ]
    grep -q "post-data= .*machine/services/stop" "$WGET_LOG"
    grep -q "post-data= .*machine/services/start" "$WGET_LOG"
    service_running
}

@test "a staged app that will not die leaves the database and the start to the dead-man: RESTORE-FAILED" {
    FAKE_STAGE_IGNORES_TERM=1 LAB_KILL_WAIT=1 \
        FAKE_WALK_HOOK='jq ".\"helix-screen\".a = 5" "$DB" >"$DB.n" && mv "$DB.n" "$DB"' farm
    [ "$status" -eq 5 ]
    contains "staged app would not stop" "$output"
    [ -e "$DEV/helix-lab/.armed" ]
    refute_grep "^start" "$SVC_LOG"
    [ "$(jq -r '."helix-screen".a' "$DB")" = 5 ]
}

@test "a key another client changed after the staged app stopped is left as that client wrote it" {
    FAKE_DB_MUTATE_NS=helix-screen FAKE_DB_MUTATE_AT=4 FAKE_DB_MUTATION='."helix-screen".a = 7' \
        FAKE_WALK_HOOK='jq ".\"helix-screen\".a = 5" "$DB" >"$DB.n" && mv "$DB.n" "$DB"' farm
    [ "$status" -eq 0 ]
    grep -qx "SKIP helix-screen a" "$OUT/rig/after/db-restore.log"
    [ "$(jq -r '."helix-screen".a' "$DB")" = 7 ]
}

@test "a database write that does not take is RESTORE-FAILED" {
    FAKE_DB_IGNORE_POST=1 FAKE_WALK_HOOK='jq ".\"helix-screen\".a = 5" "$DB" >"$DB.n" && mv "$DB.n" "$DB"' farm
    [ "$status" -eq 5 ]
    contains "Moonraker database differs after the restore" "$output"
}

@test "the service starts only after the database is put back" {
    FAKE_WALK_HOOK='jq ".\"helix-screen\".a = 5" "$DB" >"$DB.n" && mv "$DB.n" "$DB"' farm
    [ "$status" -eq 0 ]
    # The setup started the service once; the restore is the second start.
    [ "$(sed -n 2p "$BATS_TEST_TMPDIR/start-db.log")" = 1 ]
}

@test "a recorded launcher pid that no longer names the stage is never killed" {
    "$REAL_SLEEP" 100 &
    decoy=$!
    echo "$decoy" >>"$PIDS"
    FAKE_LAUNCHER_PID=$decoy farm
    [ "$status" -eq 0 ]
    kill -0 "$decoy"
}

@test "a loopback Moonraker in the device's settings is asked at the ssh host" {
    budgets 'del(.devices[0].lab.moonraker)'
    printf '{"config_version":35,"printers":{"default":{"moonraker_host":"127.0.0.1","moonraker_port":7125}}}\n' \
        >"$DEV/pd/config/helixscreen/settings.json"
    farm
    [ "$status" -eq 0 ]
    grep -q "http://rig.invalid:7125/printer/objects/query" "$CURL_LOG"
    refute_grep "127.0.0.1:7125/printer" "$CURL_LOG"
}

@test "a stage a crashed run left behind is removed before the upload" {
    mkdir -p "$DEV/helix-lab"
    : >"$DEV/helix-lab/left-behind"
    FAKE_WALK_HOOK='ls "$DEV/helix-lab" >"$BATS_TEST_TMPDIR/stage.ls"' farm
    [ "$status" -eq 0 ]
    refute_grep "left-behind" "$BATS_TEST_TMPDIR/stage.ls"
}

@test "a dead-man already armed in the stage refuses the stop" {
    : >"$PAY/stage/.armed"
    "$REAL_TAR" -cf "$PAY/lab-test.tar" -C "$PAY/stage" bin ui_xml config platform .armed
    farm
    [ "$status" -eq 2 ]
    contains "ARMED exists" "$output"
    [ ! -s "$SVC_LOG" ]
}

@test "the dead-man timer starts the service when the runner's own start failed" {
    FAKE_START_FAIL_ONCE=1 LAB_RESTORE_DEADLINE=3 LAB_KICK_MARGIN=0 LAB_SVC_TIMEOUT=4 LAB_START_WAIT=1 farm
    [ "$status" -eq 5 ]
    contains "service start: START none" "$output"
    refute service_running
    advance_until service_running
    [ "$(grep -c '^start' "$SVC_LOG")" -eq 2 ]
}

@test "the walk keeps the dead-man timer from firing under it" {
    # Armed at T0 + 10. Move the clock to T0 + 5 and wait for the walk's kick to move the
    # deadline to T0 + 15; then T0 + 12, past the first deadline, must find the stage alive.
    LAB_DEADMAN=10 FAKE_WALK_HOOK='
        set_clock() { echo "$1" >"$LAB_FAKE_CLOCK_FILE.n" && mv "$LAB_FAKE_CLOCK_FILE.n" "$LAB_FAKE_CLOCK_FILE"; }
        t0=$(cat "$LAB_FAKE_CLOCK_FILE")
        set_clock $((t0 + 5))
        i=0
        until [ "$(cat "$DEV/helix-lab/.armed")" = $((t0 + 15)) ] || [ $i -ge 1200 ]; do "$REAL_SLEEP" 0.1; i=$((i + 1)); done
        [ $i -lt 1200 ] && echo kicked >"$BATS_TEST_TMPDIR/kicked"
        set_clock $((t0 + 12))
        # The next kick, from T0 + 12, comes after the dead-man has had the moved clock to read.
        i=0
        until [ "$(cat "$DEV/helix-lab/.armed" 2>/dev/null)" = $((t0 + 22)) ] || [ $i -ge 1200 ]; do "$REAL_SLEEP" 0.1; i=$((i + 1)); done
        for e in "$DEV"/proc/*/exe; do readlink "$e"; done | grep -q /helix-lab/ && echo alive >"$BATS_TEST_TMPDIR/staged"' farm
    [ "$status" -eq 0 ]
    [ "$(cat "$BATS_TEST_TMPDIR/kicked")" = kicked ]
    [ "$(cat "$BATS_TEST_TMPDIR/staged")" = alive ]
    [ "$(grep -c '^start' "$SVC_LOG")" -eq 1 ]
}

@test "a Mainsail name key the run added is deleted alone; the rest of general is untouched" {
    echo '{"helix-screen":{"a":1},"mainsail":{"general":{"theme":"dark"}}}' >"$DB"
    FAKE_WALK_HOOK='jq ".mainsail.general.printername = \"lab\"" "$DB" >"$DB.n" && mv "$DB.n" "$DB"' farm
    [ "$status" -eq 0 ]
    [ "$(jq -c .mainsail.general "$DB")" = '{"theme":"dark"}' ]
    [ "$(cat "$OUT/rig/after/db-restore.log")" = "DELETE mainsail general.printername" ]
}

@test "a Mainsail name key the run removed is written back alone" {
    echo '{"helix-screen":{"a":1},"mainsail":{"general":{"printername":"rig","theme":"dark"}}}' >"$DB"
    FAKE_WALK_HOOK='jq "del(.mainsail.general.printername) | .mainsail.general.theme = \"light\"" "$DB" >"$DB.n" && mv "$DB.n" "$DB"' farm
    [ "$status" -eq 0 ]
    [ "$(jq -c .mainsail.general "$DB")" = '{"theme":"light","printername":"rig"}' ]
    [ "$(cat "$OUT/rig/after/db-restore.log")" = "POST mainsail general.printername" ]
}

@test "a changed key with a dot in its name is RESTORE-FAILED" {
    FAKE_WALK_HOOK='jq ".\"helix-screen\"[\"a.b\"] = 2" "$DB" >"$DB.n" && mv "$DB.n" "$DB"' farm
    [ "$status" -eq 5 ]
    contains "keys with a dot in their name changed" "$output"
    grep -qx "DOT helix-screen a.b" "$OUT/rig/after/db-restore.log"
}

@test "a stop slower than LAB_SVC_TIMEOUT is killed, so it cannot stop the service later" {
    FAKE_STOP_SLOW=1 LAB_SVC_TIMEOUT=2 LAB_STOP_DRAIN=2 farm
    [ "$status" -eq 5 ]
    # The timed-out stop was killed: released now, it has nothing left to stop the service with.
    wait_until eval '! kill -0 "$(cat "$BATS_TEST_TMPDIR/stop-slow.pid")" 2>/dev/null'
    : >"$BATS_TEST_TMPDIR/release-stop"
    service_running
}

@test "a kick finds the dead-man watcher gone and arms a fresh one" {
    LAB_DEADMAN=3 FAKE_WALK_HOOK='
        old=$(cat "$DEV/helix-lab/.watcher")
        for c in /proc/[0-9]*/cmdline; do
            line=$(tr "\000" " " <"$c" 2>/dev/null)
            case "$line" in "sh -s -- stoparm "*"$DEV/"*) kill -9 "$(basename "$(dirname "$c")")" ;; esac
        done
        # A kick finds the watcher gone and records a fresh one.
        i=0
        until [ "$(cat "$DEV/helix-lab/.watcher" 2>/dev/null)" != "$old" ] || [ $i -ge 1200 ]; do "$REAL_SLEEP" 0.1; i=$((i + 1)); done
        kill -9 "$PPID"' farm
    advance_until service_running
}

@test "the dead-man stops waiting out a print after LAB_DEADMAN_DEFER_CAP" {
    LAB_DEADMAN=3 LAB_DEADMAN_DEFER=1 LAB_DEADMAN_DEFER_CAP=1 \
        FAKE_WALK_HOOK='echo printing >"$MRSTATE"; kill -9 "$PPID"' farm
    advance_until service_running
}

@test "config backups are written back before the service starts" {
    mkdir -p "$DEV/var/lib/helixscreen"
    echo original >"$DEV/var/lib/helixscreen/settings.json.backup"
    : >"$BATS_TEST_TMPDIR/start-backup.log"
    FAKE_STAGE_WRITES_BACKUP=1 farm
    [ "$status" -eq 0 ]
    [ "$(cat "$BATS_TEST_TMPDIR/start-backup.log")" = original ]
}

@test "the printer-side half refuses an unsafe stage dir on its own" {
    remote="$BATS_TEST_TMPDIR/remote.sh"
    remote_script "$remote"
    mkdir -p "$DEV/srv/helix-lab"
    : >"$DEV/srv/helix-lab/keep"
    run sh "$remote" rmstage /srv/helix-lab /srv/helix-lab
    [ "$output" = "RMSTAGE refused: /srv/helix-lab is the install" ]
    [ -e "$DEV/srv/helix-lab/keep" ]
    run sh "$remote" rmstage /opt /opt/helix
    [ "$output" = "RMSTAGE refused: /opt is not named helix-lab" ]
    run sh "$remote" prepare /opt/helix/helix-lab /opt/helix "" "" 0
    [ "$output" = "PREPARE stage /opt/helix/helix-lab is inside the install" ]
    [ -x "$DEV/opt/helix/bin/helix-screen" ]
}

@test "after a stop that outlives its client the runner waits for the app to exit, then starts a fresh one" {
    first=$(cat "$DEV/svc.pid")
    FAKE_STOP_DETACHED=1 LAB_SVC_TIMEOUT=2 LAB_STOP_DRAIN=100 farm
    [ "$status" -eq 2 ]
    contains "NOT-A-PASS	the service stop timed out after 2s; restored" "$output"
    # The service manager's own stop is over: nothing is left to take the new app down.
    wait_until eval '! kill -0 "$(cat "$BATS_TEST_TMPDIR/stop-worker.pid")" 2>/dev/null'
    service_running
    [ "$(cat "$DEV/svc.pid")" != "$first" ]
    [ ! -e "$DEV/helix-lab" ]
}

@test "a start that times out loses only its shell: the app it launched stays up" {
    FAKE_START_HANGS=1 LAB_SVC_TIMEOUT=10 farm
    [ "$status" -eq 0 ]
    service_running
    # Only the job's shell was killed: a kill of its group would have taken the start's own
    # process (and the app beside it) before the run ended.
    kill -0 "$(cat "$BATS_TEST_TMPDIR/start-hang.pid")"
}

# The printer-side script, as lab-farm.sh sends it, with $DEV as the device's /.
remote_script() {
    { printf "R='%s'\nCHROOT=''\nSOCK=x\nCLOCK='%s'\n" "$DEV" "$LAB_FAKE_CLOCK_FILE"
      cat "$BATS_TEST_DIRNAME/../../scripts/lib/printer_side.sh"
      sed -n "/^read -r -d '' LAB_REMOTE <<'REMOTE_EOF'/,/^REMOTE_EOF/p" "$FARM" | sed '1d;$d'; } >"$1"
}

@test "two kicks with a lost watcher record leave exactly one watcher" {
    remote="$BATS_TEST_TMPDIR/remote.sh"
    remote_script "$remote"
    mkdir -p "$DEV/helix-lab"
    echo $(( $(clock_now) + 60 )) >"$DEV/helix-lab/.armed"
    first=$(sh "$remote" kick /helix-lab 60 /opt/helix 1 true 5 http://x.invalid 1 1 3>&- | sed -n 's/^KICKED //p')
    wait_until eval '[ "$(cut -d" " -f1 "$DEV/helix-lab/.watcher.lock/pid" 2>/dev/null)" = "$first" ]'
    # The record of the watcher is lost: the next kick starts another, which must yield.
    rm -f "$DEV/helix-lab/.watcher"
    sh "$remote" kick /helix-lab 60 /opt/helix 1 true 5 http://x.invalid 1 1 >/dev/null 3>&-
    one=0; wait_until kick_watchers "$remote" 1 || one=1
    owner=$(cut -d' ' -f1 "$DEV/helix-lab/.watcher.lock/pid")
    rm -f "$DEV/helix-lab/.armed"
    [ "$one" -eq 0 ]
    # The one left is the first: the second found the lock live and yielded.
    [ "$owner" = "$first" ]
}

@test "a service job record past its timeout, or whose pid is no longer the job, does not block a start" {
    remote="$BATS_TEST_TMPDIR/remote.sh"
    remote_script "$remote"
    job="$DEV/tmp/helix-lab.svc.old"
    "$REAL_SETSID" sh -c 'echo $$ >"$1"; exec sh -c "\"$REAL_SLEEP\" 100
:" "$2"' w "$job.pid" "$job" >/dev/null 2>&1 </dev/null 3>&- &
    wait_until test -s "$job.pid"
    cat "$job.pid" >>"$PIDS"

    echo "$job $(clock_now) 60" >"$DEV/tmp/helix-lab.svcjob"
    run sh "$remote" start true /opt/helix 0 1 5 /helix-lab
    contains "START busy" "$output"

    echo "$job 1000 60" >"$DEV/tmp/helix-lab.svcjob"
    run sh "$remote" start true /opt/helix 0 1 5 /helix-lab
    lacks "START busy" "$output"

    echo "$DEV/tmp/helix-lab.svc.other $(clock_now) 60" >"$DEV/tmp/helix-lab.svcjob"
    cp "$job.pid" "$DEV/tmp/helix-lab.svc.other.pid"
    run sh "$remote" start true /opt/helix 0 1 5 /helix-lab
    lacks "START busy" "$output"
}

@test "a board with no setsid is skipped before the stop" {
    FAKE_NO_SETSID=1 farm
    [ "$status" -eq 3 ]
    contains "SKIPPED	the board has no setsid" "$output"
    [ ! -s "$SVC_LOG" ]
    [ ! -e "$DEV/helix-lab" ]
}

@test "a dead-man whose runner died at a timed-out stop waits for the old app to go, then starts a fresh one" {
    first=$(cat "$DEV/svc.pid")
    LAB_DEADMAN=1 LAB_DEADMAN_DEFER=7 FAKE_STOP_DETACHED=1 FAKE_STOP_HOLDS_APP=1 FAKE_KILL_RUNNER_AT_STOP=1 \
        LAB_SVC_TIMEOUT=2 farm_pid
    [ "$status" -eq 137 ]
    # Past the deadline, with the old app still stopping, the dead-man defers instead of starting.
    advance_until armed_at 7
    refute new_service_running "$first"
    : >"$BATS_TEST_TMPDIR/release-app"
    advance_until new_service_running "$first"
}

@test "a signal at a timed-out stop restores without counting the old, still-stopping app" {
    first=$(cat "$DEV/svc.pid")
    LAB_DEADMAN_DEFER=1 LAB_RESTORE_DEADLINE=1 LAB_KICK_MARGIN=0 FAKE_STOP_DETACHED=1 \
        FAKE_STOP_HOLDS_APP=1 FAKE_INT_RUNNER_AT_STOP=1 LAB_SVC_TIMEOUT=2 LAB_START_WAIT=3 farm_pid
    [ "$status" -eq 5 ]
    contains "service start: START none" "$output"
    : >"$BATS_TEST_TMPDIR/release-app"
    advance_until new_service_running "$first"
}

@test "after a timed-out stop, an app that ran before the stop never verifies the start" {
    FAKE_STOP_DETACHED=1 FAKE_START_GHOST=1 LAB_SVC_TIMEOUT=2 LAB_STOP_DRAIN=100 LAB_START_WAIT=3 farm
    [ "$status" -eq 5 ]
    contains "service start: START none" "$output"
}

@test "a watcher that no longer owns the lock exits within a tick" {
    remote="$BATS_TEST_TMPDIR/remote.sh"
    remote_script "$remote"
    mkdir -p "$DEV/helix-lab"
    echo $(( $(clock_now) + 60 )) >"$DEV/helix-lab/.armed"
    sh "$remote" kick /helix-lab 60 /opt/helix 1 true 5 http://x.invalid 1 1 >/dev/null 3>&-
    wait_until test -s "$DEV/helix-lab/.watcher.lock/pid"
    echo "1 1" >"$DEV/helix-lab/.watcher.lock/pid"
    gone=0; wait_until kick_watchers "$remote" 0 || gone=1
    rm -f "$DEV/helix-lab/.armed"
    [ "$gone" -eq 0 ]
}

@test "a lock naming a live pid that is not the recorded watcher gets a fresh watcher" {
    remote="$BATS_TEST_TMPDIR/remote.sh"
    remote_script "$remote"
    mkdir -p "$DEV/helix-lab/.watcher.lock"
    echo $(( $(clock_now) + 60 )) >"$DEV/helix-lab/.armed"
    # A live process of the stage (its command line names the stage dir), recorded with a start
    # time that is not its own: the pid was reused.
    sh -c '"$REAL_SLEEP" 100' /helix-lab/bin/helix-launcher.sh >/dev/null 2>&1 </dev/null 3>&- &
    decoy=$!
    echo "$decoy" >>"$PIDS"
    echo "$decoy 1" >"$DEV/helix-lab/.watcher.lock/pid"
    echo "$decoy 1" >"$DEV/helix-lab/.watcher"
    run sh "$remote" kick /helix-lab 60 /opt/helix 1 true 5 http://x.invalid 1 1 3>&-
    # The fresh watcher takes the lock over from the stale record, and stays.
    took=0; wait_until eval '[ "$(cat "$DEV/helix-lab/.watcher.lock/pid" 2>/dev/null)" != "$decoy 1" ] &&
        [ -s "$DEV/helix-lab/.watcher.lock/pid" ]' || took=1
    one=0; kick_watchers "$remote" 1 || one=1
    rm -f "$DEV/helix-lab/.armed"
    [ "$took" -eq 0 ]
    [ "$one" -eq 0 ]
    [ "$output" != "KICKED $decoy" ]
}

@test "a Moonraker URL with no port means port 80 for the service API" {
    budgets '.devices[0].lab.stop_via = "moonraker-service" | .devices[0].lab.moonraker = "http://rig.invalid"
        | del(.devices[0].service_stop, .devices[0].service_start)'
    farm
    [ "$status" -eq 0 ]
    grep -q "127.0.0.1:80/machine/services/stop?service=helixscreen" "$CURL_LOG"
    grep -q "127.0.0.1:80/machine/services/start?service=helixscreen" "$CURL_LOG"
}

@test "a payload whose config/settings.json is a link is refused, and nothing is written through it" {
    echo decoy >"$DEV/decoy.json"
    ln -s "$DEV/decoy.json" "$PAY/stage/config/settings.json"
    make_payload
    farm
    [ "$status" -eq 2 ]
    contains "config/settings.json is a link" "$output"
    [ "$(cat "$DEV/decoy.json")" = decoy ]
    [ ! -s "$SVC_LOG" ]
}

@test "a staged app that writes the real settings is stopped at once; the file is written back before the start" {
    real="$DEV/pd/config/helixscreen/settings.json"
    sum=$(sha256sum <"$real")
    : >"$BATS_TEST_TMPDIR/start-settings.log"
    FAKE_STAGE_WRITES_REAL=1 farm
    [ "$status" -eq 5 ]
    contains "the staged app wrote the real /pd/config/helixscreen/settings.json while it ran" "$output"
    [ ! -s "$WALK_LOG" ]
    [ "$(sha256sum <"$real")" = "$sum" ]
    [ "$(tail -n 1 "$BATS_TEST_TMPDIR/start-settings.log")" = "$sum" ]
}

@test "a real settings write during the walk is caught after it and written back" {
    real="$DEV/pd/config/helixscreen/settings.json"
    sum=$(sha256sum <"$real")
    FAKE_WALK_HOOK='echo "{\"config_version\":37}" >"$DEV/pd/config/helixscreen/settings.json"' farm
    [ "$status" -eq 5 ]
    contains "the staged app wrote the real /pd/config/helixscreen/settings.json while it ran" "$output"
    [ "$(sha256sum <"$real")" = "$sum" ]
}

@test "what the real service writes while it stops is part of the baseline, not a staged-app write" {
    FAKE_STOP_LOGS=1 farm
    [ "$status" -eq 0 ]
    contains "	rig	PASS	" "$output"
}

@test "a modal the walk did not open is captured: the layer tree and a screenshot" {
    FAKE_WALK_RC=4 farm
    [ "$status" -eq 2 ]
    [ -s "$OUT/rig/modal-ls.json" ]
    [ "$(cat "$OUT/rig/modal.png")" = PNG ]
    grep -q "^ctl ls" "$CTL_LOG"
}

@test "a file the staged app adds to a board state root is RESTORE-FAILED; its cache is not counted" {
    mkdir -p "$DEV/usr/data/helixscreen-state"
    echo keep >"$DEV/usr/data/helixscreen-state/kept"
    FAKE_STAGE_WRITES=/usr/data/helixscreen-state/cache/thumb farm
    [ "$status" -eq 0 ]
    FAKE_STAGE_WRITES=/usr/data/helixscreen-state/device_id farm
    [ "$status" -eq 5 ]
    contains "state directories differ" "$output"
    grep -q "device_id" "$OUT/rig/after/states.diff"
}

@test "a stray file beside the real config, or a safe-mode flag, is RESTORE-FAILED" {
    FAKE_STAGE_WRITES=/pd/config/helixscreen/helixscreen.env.pre-restore farm
    [ "$status" -eq 5 ]
    grep -q "helixscreen.env.pre-restore" "$OUT/rig/after/states.diff"

    rm -rf "$OUT" "$LAB_STATE" "$DEV/pd/config/helixscreen/helixscreen.env.pre-restore"
    FAKE_STAGE_WRITES=/tmp/helix-screen-safe-mode.flag farm
    [ "$status" -eq 5 ]
    grep -q "safe-mode.flag present" "$OUT/rig/after/states.diff"
}

@test "a config link to a directory has that directory checked too" {
    mkdir -p "$DEV/pd/themes"
    echo '{}' >"$DEV/pd/themes/dark.json"
    ln -s /pd/themes "$DEV$APP_INSTALL/config/themes"
    FAKE_STAGE_WRITES=/pd/themes/new.json farm
    [ "$status" -eq 5 ]
    grep -q "/pd/themes/new.json" "$OUT/rig/after/states.diff"
}

@test "a config target check that gets no answer stops the stage as a failure" {
    FAKE_TARGETS_SILENT=1 farm
    [ "$status" -eq 5 ]
    contains "the check got no answer" "$output"
    [ ! -s "$WALK_LOG" ]
}

@test "a payload with a link inside a copied config directory is refused" {
    mkdir -p "$PAY/stage/config/themes"
    ln -s "$DEV/decoy" "$PAY/stage/config/themes/evil.json"
    make_payload
    farm
    [ "$status" -eq 2 ]
    contains "config/themes holds a link" "$output"
    [ ! -s "$SVC_LOG" ]
}

@test "a set PA-sweep driver latch skips the device untouched, before the claim or before the stop" {
    FAKE_TMC_STATUS='{"output_pin enable_pin_tmc_x":{"value":1}}' farm
    [ "$status" -eq 3 ]
    contains "PA-sweep driver latch set (output_pin enable_pin_tmc_x)" "$output"
    [ ! -s "$CLAIM_LOG" ]

    rm -rf "$OUT"
    FAKE_TMC_LATER='{"output_pin enable_pin_tmc_y":{"value":1},"output_pin enable_pin_tmc_x":{"value":0}}' farm
    [ "$status" -eq 3 ]
    contains "PA-sweep driver latch set (output_pin enable_pin_tmc_y)" "$output"
    [ ! -s "$SVC_LOG" ]
    [ ! -e "$DEV/helix-lab" ]

    rm -rf "$OUT" "$BATS_TEST_TMPDIR/tmc.asks"
    FAKE_TMC_STATUS='{"output_pin enable_pin_tmc_x":{"value":0},"output_pin enable_pin_tmc_y":{"value":0}}' farm
    [ "$status" -eq 0 ]
}

@test "settings older than config_version 35 skip the device untouched" {
    jq '.config_version = 34' "$DEV/pd/config/helixscreen/settings.json" >"$BATS_TEST_TMPDIR/s.json"
    cp "$BATS_TEST_TMPDIR/s.json" "$DEV/pd/config/helixscreen/settings.json"
    farm
    [ "$status" -eq 3 ]
    contains "settings config_version 34 is older than 35" "$output"
    [ ! -s "$SVC_LOG" ]

    rm -rf "$OUT"
    jq '.config_version = 34.0' "$DEV/pd/config/helixscreen/settings.json" >"$BATS_TEST_TMPDIR/s.json"
    cp "$BATS_TEST_TMPDIR/s.json" "$DEV/pd/config/helixscreen/settings.json"
    farm
    [ "$status" -eq 3 ]
    contains "settings config_version 34 is older than 35" "$output"
    [ ! -s "$SVC_LOG" ]
}

@test "the safe-mode flag is looked for inside the chroot" {
    remote="$BATS_TEST_TMPDIR/remote.sh"
    { printf "R='%s'\nCHROOT='/cr'\nSOCK=x\n" "$DEV"
      cat "$BATS_TEST_DIRNAME/../../scripts/lib/printer_side.sh"
      sed -n "/^read -r -d '' LAB_REMOTE <<'REMOTE_EOF'/,/^REMOTE_EOF/p" "$FARM" | sed '1d;$d'; } >"$remote"
    mkdir -p "$DEV/cr/tmp"
    : >"$DEV/cr/tmp/helix-screen-safe-mode.flag"
    run sh "$remote" manifest /opt/helix ""
    contains "S /tmp/helix-screen-safe-mode.flag present" "$output"
}

@test "a state root that is a link is walked" {
    mkdir -p "$DEV/data/real-state" "$DEV/usr/data"
    ln -s "$DEV/data/real-state" "$DEV/usr/data/helixscreen-state"
    FAKE_STAGE_WRITES=/data/real-state/device_id farm
    [ "$status" -eq 5 ]
    grep -q "/usr/data/helixscreen-state/device_id" "$OUT/rig/after/states.diff"
}

@test "a webcam the run changed is put back in place" {
    jq '.webcams = {cam1: {name: "Printer", stream_url: "/a"}, cam2: {name: "Bed", stream_url: "/b"}}' "$DB" >"$DB.n"
    mv "$DB.n" "$DB"
    FAKE_WALK_HOOK='jq ".webcams.cam1.stream_url = \"/changed\"" "$DB" >"$DB.n" && mv "$DB.n" "$DB"' farm
    [ "$status" -eq 0 ]
    grep -qx "POST webcams cam1" "$OUT/rig/after/db-restore.log"
    [ "$(jq -r .webcams.cam1.stream_url "$DB")" = /a ]
    grep -q "/server/webcams/list" "$CURL_LOG"
    refute_grep "namespace=webcams" "$CURL_LOG"
}

@test "a webcam the run removed is posted again, and its new uid fails the restore naming both uids" {
    jq '.webcams = {cam1: {name: "Printer", stream_url: "/a"}, cam2: {name: "Bed", stream_url: "/b"}}' "$DB" >"$DB.n"
    mv "$DB.n" "$DB"
    FAKE_WALK_HOOK='jq ".webcams.cam1.stream_url = \"/changed\" | del(.webcams.cam2)" "$DB" >"$DB.n" && mv "$DB.n" "$DB"' farm
    [ "$status" -eq 5 ]
    contains "RESTORE-FAILED" "$output"
    contains "cam2 is now re-Bed" "$output"
    refute_grep "^PASS" "$OUT/rig/verdict.tsv"
    grep -qx "POST webcams cam1" "$OUT/rig/after/db-restore.log"
    grep -qx "READD webcams cam2" "$OUT/rig/after/db-restore.log"
    grep -q "/server/webcams/list" "$CURL_LOG"
    refute_grep "namespace=webcams" "$CURL_LOG"
    [ "$(jq -r .webcams.cam1.stream_url "$DB")" = /a ]
    [ "$(jq -c '[.webcams[] | .name] | sort' "$DB")" = '["Bed","Printer"]' ]
}

@test "a Moonraker without the webcam API counts as no webcams, and webcams from moonraker.conf are left alone" {
    farm
    [ "$status" -eq 0 ]
    [ "$(cat "$OUT/rig/before/db/webcams.json")" = "{}" ]

    rm -rf "$OUT"
    FAKE_NO_WEBCAM_API=1 farm
    [ "$status" -eq 0 ]
    [ "$(cat "$OUT/rig/before/db/webcams.json")" = "{}" ]
}

@test "a real settings.json, printers beside a boolean switch, gets its stage edit" {
    cp "$BATS_TEST_DIRNAME/fixtures/lab-farm/k1c-settings.json" "$DEV/pd/config/helixscreen/settings.json"
    farm
    [ "$status" -eq 0 ]
    jq -e '.telemetry_enabled == false and .printers.show_printer_switcher == false
           and .printers.default.zoffset_persistence_enable_sent == true
           and .printers.default.leds.auto_state.enabled == false' "$OUT/rig/stage-settings.json"
    # First-launch prompts the staged build would otherwise open over the walk.
    jq -e '.plugin_install_declined == true
           and .tour.completed == true and .tour.last_seen_version >= 1000000
           and .display.screensaver_migration_notice_pending == false
           and .upgrade_nudge.intensity == "off" and .update.rollback_notice == ""
           and .printers.default.hardware_setup_deferred == false' "$OUT/rig/stage-settings.json"
    # The device's own settings.json is never written.
    cmp "$BATS_TEST_DIRNAME/fixtures/lab-farm/k1c-settings.json" "$DEV/pd/config/helixscreen/settings.json"
}

@test "a stage edit that fails ends NOT-A-PASS with jq's reason, untouched, claim released, clean exit" {
    printf '%s\n' '{"config_version":35,"update":7,"printers":{"default":{"moonraker_host":"rig.invalid"}}}' \
        >"$DEV/pd/config/helixscreen/settings.json"
    farm
    [ "$status" -eq 2 ]
    contains "NOT-A-PASS" "$output"
    contains "settings.json: jq: error" "$output"
    contains "Cannot index number" "$output"
    lacks "unbound variable" "$output"
    [ ! -s "$SVC_LOG" ]
    [ ! -e "$DEV/helix-lab" ]
    tail -n 1 "$CLAIM_LOG" | grep -q "^release-if-owned-by [0-9]* device:rig$"
    [ ! -e "$LAB_STATE/quarantine/rig" ]
}

@test "an edit to the runner's file during a run feeds the running shell nothing" {
    tree="$BATS_TEST_TMPDIR/tree"
    mkdir -p "$tree/scripts" "$tree/config"
    cp -R "$BATS_TEST_DIRNAME/../../scripts/lib" "$tree/scripts/"
    cp "$FARM" "$BATS_TEST_DIRNAME/../../scripts/lab-smoke.sh" \
        "$BATS_TEST_DIRNAME/../../scripts/deploy-stop-app-remote.sh" "$tree/scripts/"
    cp "$BATS_TEST_DIRNAME/../../config/restore-user-config.sh" "$tree/config/"
    export FARM="$tree/scripts/lab-farm.sh"
    # Thirteen bytes in front, the length of a call line: the old read offset now sits one
    # line further back.
    FAKE_WALK_HOOK='[ -e "$FARM.n" ] || { { printf "%012d\n" 0; cat "$FARM"; } >"$FARM.n" && cat "$FARM.n" >"$FARM"; }' farm
    [ "$status" -eq 0 ]
    [ "$(grep -c "lab-farm: rig (" <<<"$output")" -eq 1 ]
    lacks "unbound variable" "$output"
    lacks "command not found" "$output"
}

@test "a pass names the screens the walk skipped as not on this device" {
    FAKE_WALK_HOOK='printf "settings-row_sound\tSKIP\trow_sound is hidden on this device\n" >>"$out/summary.tsv"' farm
    [ "$status" -eq 0 ]
    contains "PASS	every screen passed; not on this device: settings-row_sound" "$output"
}

@test "the staged app's log and its launcher's output are kept after a pass and after a failed walk" {
    farm
    [ "$status" -eq 0 ]
    [ "$(tail -n 1 "$OUT/rig/app.log")" = "staged app log end" ]
    grep -qx "launcher output" "$OUT/rig/launcher.log"
    [ ! -e "$DEV/helix-lab" ]

    rm -rf "$OUT"
    FAKE_WALK_RC=1 farm
    [ "$status" -eq 1 ]
    [ "$(tail -n 1 "$OUT/rig/app.log")" = "staged app log end" ]
    [ ! -e "$DEV/helix-lab" ]
}

@test "a staged log longer than LAB_APP_LOG_MAX keeps only its last LAB_APP_LOG_MAX bytes" {
    LAB_APP_LOG_MAX=1000 FAKE_APP_LOG_BYTES=5000 farm
    [ "$status" -eq 0 ]
    [ "$(wc -c <"$OUT/rig/app.log")" -eq 1000 ]
    [ "$(tail -n 1 "$OUT/rig/app.log")" = "staged app log end" ]
}

@test "a staged app that wrote no log, and a launcher that said nothing, leave no empty files" {
    FAKE_APP_NO_LOG=1 farm
    [ "$status" -eq 0 ]
    [ ! -e "$OUT/rig/app.log" ]
    [ ! -e "$OUT/rig/launcher.log" ]
}

# The runner's own kicker, signal traps and EXIT trap, lifted out of lab-farm.sh into a
# harness whose lf_on_exit only records which process ran it.
kicker_harness() {
    { echo 'set -uo pipefail'
      echo 'LAB_DEADMAN=3 LAB_WALK_CAP=60 LF_IN_EXIT=0 D_KICKER="" D_NAME=rig D_MR=http://x LF_SIGNALED=""'
      echo 'LAB_MUX_DIR=$(mktemp -d) SELF=/bin/false'
      echo 'lf_now() { echo 1000; }; lf_kick() { :; }; farm_budgets_cleanup() { :; }'
      echo 'lf_on_exit() { echo "ON_EXIT $BASHPID main=$$" >>"$HARNESS_LOG"; return 0; }'
      sed -n '/^lf_restore_traps() {/,/^}/p; /^lf_kicker_start() {/,/^}/p; /^lf_kicker_stop() {/,/^}/p
              /^lf_proc_gone() {/,/^}/p' "$FARM"
      grep -m1 "^ *trap '.*lf_on_exit" "$FARM" | sed 's/^ *//'
      # A renamed function, or one whose closing brace moved, would lift nothing.
      echo 'declare -F lf_kicker_start lf_kicker_stop lf_proc_gone lf_restore_traps >/dev/null || exit 99'
      echo 'lf_restore_traps'
      echo 'for _ in $(seq 1 "$1"); do lf_kicker_start; lf_kicker_stop; done'
      echo 'echo DONE >>"$HARNESS_LOG"'; } >"$BATS_TEST_TMPDIR/kicker-harness.sh"
}

@test "a kicker stopped as soon as it starts never runs the runner's EXIT trap, and never hangs the stop" {
    kicker_harness
    export HARNESS_LOG="$BATS_TEST_TMPDIR/harness.log"
    run timeout 120 bash "$BATS_TEST_TMPDIR/kicker-harness.sh" 150
    [ "$status" -eq 0 ]
    grep -qx DONE "$HARNESS_LOG"
    # The one EXIT trap that runs is the runner's own, at its end.
    [ "$(grep -c '^ON_EXIT' "$HARNESS_LOG")" -eq 1 ]
    grep -Eq '^ON_EXIT ([0-9]+) main=\1$' "$HARNESS_LOG"
}

@test "a runner that fails mid-run restores and says it failed, naming the command and its line, never 'interrupted'" {
    LAB_TEST_FAIL_AT=walk farm
    [ "$status" -eq 2 ]
    lacks "interrupted" "$output"
    contains "rig: the runner failed with the service stopped" "$output"
    grep -q "	rig	NOT-A-PASS	the runner failed (exit 1) at line [0-9][0-9]*: : \"\$lab_test_unset\"; restored" "$OUT/verdicts.tsv"
    # Restored once, the claim given back, nothing quarantined.
    [ "$(grep -c '^start' "$SVC_LOG")" -eq 1 ]
    tail -n 1 "$CLAIM_LOG" | grep -q "^release-if-owned-by [0-9]* device:rig$"
    [ ! -e "$LAB_STATE/quarantine/rig" ]
    service_running
    [ ! -e "$DEV/helix-lab" ]
}

@test "a runner that fails after a device's verdict still writes a row: the run's own, exit 2" {
    budgets '.devices += [.devices[0] | .name = "rig2"]'
    LAB_TEST_FAIL_AT=verdict farm
    [ "$status" -eq 2 ]
    grep -q "	rig	PASS	" "$OUT/verdicts.tsv"
    grep -q "	-	NOT-A-PASS	the runner failed (exit 1) at line [0-9][0-9]*: " "$OUT/verdicts.tsv"
    refute_grep "	rig2	" "$OUT/verdicts.tsv"
    [ "$(wc -l <"$OUT/verdicts.tsv")" -eq 2 ]
    tail -n 1 "$CLAIM_LOG" | grep -q "^release-if-owned-by [0-9]* device:rig$"
}

@test "a restore that itself dies in the EXIT trap quarantines the device as RESTORE-FAILED, exit 5" {
    LAB_TEST_FAIL_AT=restore FAKE_WALK_HOOK='kill -INT "$PPID"' farm
    [ "$status" -eq 5 ]
    grep -q "	rig	RESTORE-FAILED	the restore itself failed (exit 1)" "$OUT/verdicts.tsv"
    [ -s "$LAB_STATE/quarantine/rig" ]
    [ "$(grep -c RESTORE "$OUT/verdicts.tsv")" -eq 1 ]
}

@test "INT during the walk restores the printer cleanly from the EXIT trap: exit 130, no restore failure" {
    FAKE_WALK_HOOK='kill -INT "$PPID"' farm
    [ "$status" -eq 130 ]
    contains "rig: interrupted with the service stopped; restoring" "$output"
    lacks "RESTORE" "$output"
    lacks "the runner failed" "$output"
    [ "$(grep -c '^start' "$SVC_LOG")" -eq 1 ]
    tail -n 1 "$CLAIM_LOG" | grep -q "^release-if-owned-by [0-9]* device:rig$"
    [ ! -e "$LAB_STATE/quarantine/rig" ]
    service_running
    [ ! -e "$DEV/helix-lab" ]
    [ ! -e "$DEV/helix-lab/.armed" ]
}

@test "lf_proc_gone tells a running child from an exited one, with or without ps on PATH" {
    eval "$(sed -n '/^lf_proc_gone() {/,/^}/p' "$FARM")"
    declare -F lf_proc_gone >/dev/null
    "$REAL_SLEEP" 30 >/dev/null 2>&1 3>&- & live=$!
    sh -c 'exit 0' >/dev/null 2>&1 3>&- & dead=$!
    # Exited: reaped by now, or a zombie.
    wait_until eval '[ ! -e /proc/$dead ] || [ "$(sed "s/.*) //" /proc/$dead/stat 2>/dev/null | cut -d" " -f1)" = Z ]'
    # A PATH with the text tools and no ps.
    mkdir -p "$BATS_TEST_TMPDIR/no-ps"
    ln -s "$(command -v sed)" "$(command -v cut)" "$BATS_TEST_TMPDIR/no-ps/"
    saved=$PATH
    for path in "$saved" "$BATS_TEST_TMPDIR/no-ps"; do
        PATH=$path
        if lf_proc_gone "$live"; then PATH=$saved; false; fi
        lf_proc_gone "$dead" || { PATH=$saved; false; }
    done
    PATH=$saved
    kill "$live"; wait "$live" "$dead" 2>/dev/null || true
    lf_proc_gone "$dead"
}
