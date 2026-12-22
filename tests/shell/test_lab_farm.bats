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

@test "the dead-man timer is armed before the stop: a runner and call killed at the stop still get the service back" {
    LAB_DEADMAN=2 FAKE_KILL_AT_STOP=1 farm_pid
    [ "$status" -eq 137 ]
    advance_until service_running
    [ "$(grep -c '^start' "$SVC_LOG")" -eq 1 ]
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

@test "a staged app that will not die leaves the database and the start to the dead-man: RESTORE-FAILED" {
    FAKE_STAGE_IGNORES_TERM=1 LAB_KILL_WAIT=1 \
        FAKE_WALK_HOOK='jq ".\"helix-screen\".a = 5" "$DB" >"$DB.n" && mv "$DB.n" "$DB"' farm
    [ "$status" -eq 5 ]
    contains "staged app would not stop" "$output"
    [ -e "$DEV/helix-lab/.armed" ]
    refute_grep "^start" "$SVC_LOG"
    [ "$(jq -r '."helix-screen".a' "$DB")" = 5 ]
}

# The printer-side script, as lab-farm.sh sends it, with $DEV as the device's /.
remote_script() {
    { printf "R='%s'\nCHROOT=''\nSOCK=x\nCLOCK='%s'\n" "$DEV" "$LAB_FAKE_CLOCK_FILE"
      cat "$BATS_TEST_DIRNAME/../../scripts/lib/printer_side.sh"
      sed -n "/^read -r -d '' LAB_REMOTE <<'REMOTE_EOF'/,/^REMOTE_EOF/p" "$FARM" | sed '1d;$d'; } >"$1"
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

