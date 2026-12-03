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
    export LAB_STABLE=0 LAB_PING_WAIT=4 LAB_DEADMAN_TICK=1 LAB_RESTORE_POLL=0 SETTLE=0
    export LAB_START_WAIT=3 LAB_DRM_WAIT=3 LAB_RESTORE_WAIT=5
    export LAB_SMOKE="$FIX/lab-smoke" LAB_SNAPSHOT="$FIX/snapshot" HELIX_CLAIM="$FIX/helix-claim"
    REAL_TAR=$(command -v tar)
    export REAL_TAR
    : >"$PIDS"; : >"$TURN"; : >"$SVC_LOG"; : >"$CLAIM_LOG"; : >"$SSH_LOG"
    mkdir -p "$FIX" "$PAY/stage/bin" "$PAY/stage/ui_xml" "$PAY/stage/config" "$PAY/stage/platform" \
        "$DEV/proc" "$DEV/tmp" "$DEV/dev/dri" "$DEV/svc" "$DEV/pd/config/helixscreen" \
        "$DEV$APP_INSTALL/bin" "$DEV$APP_INSTALL/config" "$DEV$APP_INSTALL/ui_xml"
    : >"$DEV/dev/dri/card0"

    # A HelixScreen stand-in, visible under $DEV/proc by its own pid until it is killed.
    cat >"$FIX/fakeapp" <<'SH'
#!/bin/sh
P="$DEV/proc/$$"
mkdir -p "$P/fd"
printf '%s\0' "$1" >"$P/cmdline"
ln -s "$1" "$P/exe"
printf 'VmRSS:\t   12345 kB\n' >"$P/status"
[ -n "${FAKE_DRM_FD:-}" ] && ln -s /dev/dri/card0 "$P/fd/3"
echo $$ >>"$PIDS"
trap 'rm -rf "$P"; exit 0' TERM
while :; do sleep 0.1; done
SH
    # The service: start runs the install's app, stop kills it. Each logs whether the DRM hold
    # was in place at the time.
    cat >"$DEV/svc/start" <<'SH'
#!/bin/sh
echo "start hold=$([ -e "$DEV/tmp/helix-lab.drmhold" ] && echo yes || echo no)" >>"$SVC_LOG"
[ -n "${FAKE_START_FAIL:-}" ] && exit 1
FAKE_DRM_FD=${FAKE_SVC_DRM-1} "$FIX/fakeapp" "$DEV$APP_INSTALL/bin/helix-screen" >/dev/null 2>&1 </dev/null &
i=0; while [ ! -e "$DEV/proc/$!/exe" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
echo $! >"$DEV/svc.pid"
SH
    cat >"$DEV/svc/stop" <<'SH'
#!/bin/sh
echo "stop hold=$([ -e "$DEV/tmp/helix-lab.drmhold" ] && echo yes || echo no)" >>"$SVC_LOG"
p=$(cat "$DEV/svc.pid" 2>/dev/null)
[ -n "$p" ] && kill "$p"
i=0; while [ -e "$DEV/proc/$p" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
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
exec "$FIX/fakeapp" "$here/helix-screen"
SH
    printf 'remote_control=yes\ndiag_uploads=no\n' >"$PAY/stage/bin/.build-features"
    printf '#!/bin/sh\n' >"$PAY/stage/bin/helix-splash"
    printf '#!/bin/sh\n' >"$PAY/stage/bin/helix-watchdog"
    printf 'platform_pre_start() { :; }\n' >"$PAY/stage/platform/hooks.sh"
    echo '<y/>' >"$PAY/stage/ui_xml/y.xml"
    echo '{}' >"$PAY/stage/config/printer_database.json"
    chmod +x "$PAY/stage/bin/"*
    make_payload

    budgets '.'
    echo '{"helix-screen":{"a":1,"b":2},"mainsail":{"general":{"printername":"rig"}}}' >"$DB"

    # The device is this machine: ssh runs its last argument here. A host naming down.invalid
    # is unreachable.
    mock_command_script ssh '
printf "ssh %s\n" "$*" >>"$SSH_LOG"
for a; do case "$a" in *down.invalid*) exit 255 ;; esac; done
for last; do :; done
exec sh -c "$last"'
    mock_command_script sshpass 'printf "sshpass SSHPASS=%s\n" "$SSHPASS" >>"$SSH_LOG"; shift; exec "$@"'
    for c in make scp; do
        mock_command_script "$c" "echo \"$c \$*\" >>\"\$UNEXPECTED\"; exit 99"
    done
    mock_command_script chroot 'echo "chroot $*" >>"$UNEXPECTED"; exit 99'
    cat >"$FIX/helix-claim" <<'SH'
#!/bin/sh
echo "$*" >>"$CLAIM_LOG"
[ "$1" = take ] && exit "${FAKE_CLAIM_RC:-0}"
exit 0
SH
    cat >"$FIX/snapshot" <<'SH'
#!/bin/sh
[ "$1" = --diff ] && exit "${FAKE_SNAP_DIFF_RC:-0}"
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
    cat >"$BATS_TEST_TMPDIR/bin/curl" <<'SH'
#!/usr/bin/env bash
echo "curl $*" >>"$CURL_LOG"
url=""; method=GET; ns=""; key=""
while [ $# -gt 0 ]; do
    case "$1" in
        -X) method=$2; shift 2 ;;
        --data-urlencode) case "$2" in namespace=*) ns=${2#namespace=} ;; key=*) key=${2#key=} ;; esac; shift 2 ;;
        --data|--max-time|-H) shift 2 ;;
        http*) url=$1; shift ;;
        *) shift ;;
    esac
done
case "$url" in
*print_stats*)
    st=${FAKE_STATE:-standby}
    if [ -n "${STATES:-}" ]; then
        echo x >>"$TURN"; n=$(wc -l <"$TURN")
        set -- $STATES
        while [ "$n" -gt 1 ] && [ $# -gt 1 ]; do shift; n=$((n - 1)); done
        st=$1
    fi
    [ "$st" = unreadable ] && exit 7
    printf '{"result": {"status": {"print_stats": {"state": "%s"}}}}' "$st" ;;
*/server/database/item*)
    case $method in
        GET) v=$(jq -c --arg ns "$ns" '.[$ns]' "$DB")
             if [ "$v" = null ]; then echo '{"error":{"code":404}}'; else printf '{"result":{"value":%s}}' "$v"; fi ;;
        POST) body=$(cat)
              jq --argjson b "$body" '.[$b.namespace][$b.key] = $b.value' "$DB" >"$DB.n" && mv "$DB.n" "$DB" ;;
        DELETE) jq --arg ns "$ns" --arg k "$key" 'del(.[$ns][$k]) | if .[$ns] == {} then del(.[$ns]) else . end' \
                    "$DB" >"$DB.n" && mv "$DB.n" "$DB" ;;
    esac ;;
*) exit 7 ;;
esac
SH
    chmod +x "$BATS_TEST_TMPDIR/bin/curl"

    "$DEV/svc/start"
    : >"$SVC_LOG"
}

teardown() {
    rm -f "$DEV/lab/.armed" "$DEV/tmp/helix-lab.drmhold"
    local p
    for p in $(cat "$PIDS" 2>/dev/null); do kill "$p" 2>/dev/null || true; done
}

settings() { # <home layout widgets JSON>
    printf '{"printers":{"default":{"moonraker_host":"rig.invalid"}},"home_layout":{"widgets":%s}}\n' "$1" \
        >"$DEV/pd/config/helixscreen/settings.json"
}

make_payload() {
    "$REAL_TAR" -cf "$PAY/lab-test.tar" -C "$PAY/stage" bin ui_xml config platform
}

# budgets <jq filter>: one lab row, "rig", edited by the filter.
budgets() {
    jq -n --arg dev "$DEV" "{devices: [{name: \"rig\", ssh: \"root@rig.invalid\",
        service_stop: (\$dev + \"/svc/stop\"), service_start: (\$dev + \"/svc/start\"),
        lab: {platform: \"lab-test\", install_dir: \"/opt/helix\", stage_dir: \"/lab\",
              moonraker: \"http://rig.invalid:7125\"}}]} | $1" >"$BUDGETS"
}

farm() { run "$FARM" --out "$OUT" --payload-dir "$PAY" "$@" abc1234def; }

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
    [ ! -e "$DEV/lab" ]
    grep -q "release-if-owned-by" "$CLAIM_LOG"
}

@test "an app running from outside the row's install dir is skipped untouched" {
    budgets '.devices[0].lab.install_dir = "/opt/other"'
    farm
    [ "$status" -eq 3 ]
    contains "not the row's install_dir /opt/other" "$output"
    [ ! -s "$SVC_LOG" ]
    [ ! -e "$DEV/lab" ]
}

@test "a full pass leaves the install, both link targets and the links byte-identical, and removes the stage" {
    before=$(device_tree)
    farm
    [ "$status" -eq 0 ]
    contains "PASS	every screen passed	helix-screen 1.1.0-installed	abc1234def	-	dev-feature build" "$output"
    [ "$(device_tree)" = "$before" ]
    [ ! -e "$DEV/lab" ]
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
    FAKE_WALK_HOOK='cp -R "$DEV/lab" "$BATS_TEST_TMPDIR/seen"' farm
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
    [ ! -e "$DEV/lab" ]
}

@test "a staged app that never answers ping is restored at once, NOT-A-PASS" {
    FAKE_NO_PING=1 LAB_PING_WAIT=2 farm
    [ "$status" -eq 2 ]
    contains "never answered ping" "$output"
    [ ! -s "$WALK_LOG" ]
    grep -q "^start" "$SVC_LOG"
    service_running
    [ ! -e "$DEV/lab" ]
}

@test "busy at restore time waits for idle, then restores" {
    STATES="standby standby standby printing printing standby" LAB_RESTORE_POLL=1 LAB_RESTORE_WAIT=30 farm
    [ "$status" -eq 0 ]
    contains "PASS" "$output"
    [ "$(wc -l <"$TURN")" -ge 6 ]
    service_running
    [ ! -e "$DEV/lab" ]
}

@test "busy past LAB_RESTORE_WAIT is RESTORE-PENDING: staged app left running, claim kept, exit 5" {
    STATES="standby standby standby printing" LAB_RESTORE_WAIT=0 farm
    [ "$status" -eq 5 ]
    [ "$(grep -c "RESTORE-PENDING" <<<"$output")" -eq 1 ]
    lacks "	rig	PASS	" "$output"
    [ ! -s "$SVC_LOG" ] || refute_grep "^start" "$SVC_LOG"
    [ -e "$DEV/lab/bin/helix-screen" ]
    tail -n 1 "$CLAIM_LOG" | grep -q "^take device:rig lab-smoke --note RESTORE PENDING"
    [ -s "$LAB_STATE/quarantine/rig" ]
}

@test "a service that will not start is RESTORE FAILED: claim kept, quarantined, exit 5, next run skips" {
    FAKE_START_FAIL=1 farm
    [ "$status" -eq 5 ]
    contains "RESTORE FAILED on rig (root@rig.invalid)" "$output"
    contains "service start: START none" "$output"
    contains "service stopped; staged app gone; stage dir gone" "$output"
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
    FAKE_WALK_HOOK='jq ".\"helix-screen\".a = 5 | .\"helix-screen\".c = 3 | .lane_data = {x: 1}" "$DB" >"$DB.n" && mv "$DB.n" "$DB"' farm
    [ "$status" -eq 0 ]
    [ "$(jq -S . "$DB")" = "$before" ]
    grep -qx "POST helix-screen a" "$OUT/rig/after/db-restore.log"
    grep -qx "DELETE helix-screen c" "$OUT/rig/after/db-restore.log"
    grep -qx "DELETE lane_data x" "$OUT/rig/after/db-restore.log"
    refute_grep "mainsail" "$OUT/rig/after/db-restore.log"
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
    FAKE_SVC_DRM= farm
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
    RIG_PASSWORD=hunter2 farm
    [ "$status" -eq 0 ]
    grep -q "sshpass SSHPASS=hunter2" "$SSH_LOG"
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
    [ "$(sed -n 1p "$SSH_LOG")" = "chroot '$DEV/cr' '/lab/bin/helix-screen' ctl '--json' '-s' '/tmp/helix-lab.sock' 'screenshot' '/lab/shots/shot one.png' '--stable'" ]
    [ "$(sed -n 2p "$SSH_LOG")" = "cat '$DEV/cr/lab/shots/shot one.png'" ]
    [ "$(cat "$BATS_TEST_TMPDIR/shot one.png")" = PNG ]

    : >"$SSH_LOG"
    run "$FARM" --ctl-for rig ctl text "it's"
    [ "$(cat "$SSH_LOG")" = "chroot '$DEV/cr' '/lab/bin/helix-screen' ctl 'text' 'it'\''s'" ]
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
    [ ! -e "$DEV/lab" ]
    refute_grep "tar -xf" "$SSH_LOG"
    grep -q "^take device:rig" "$CLAIM_LOG"
    grep -q "^release-if-owned-by" "$CLAIM_LOG"
}

@test "the dead-man timer brings the service back when the runner dies mid-walk" {
    LAB_DEADMAN=2 FAKE_WALK_HOOK='kill -9 "$PPID"; sleep 1' farm
    for _ in $(seq 1 50); do service_running && break; sleep 0.2; done
    service_running
    grep -q "^start" "$SVC_LOG"
    [ ! -e "$DEV/lab/.armed" ]
    [ -z "$(ls "$DEV/proc" | while read -r p; do readlink "$DEV/proc/$p/exe"; done | grep "/lab/bin/")" ]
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
