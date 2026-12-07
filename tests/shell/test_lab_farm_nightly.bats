#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# The unattended lab farm (#1910): scripts/lab-farm-nightly.sh with git, make, docker, ssh and
# the frozen lab-farm.sh stood in for; and the thelio gate as install-thelio-gate.sh installs
# it, running the real helix-claim against a scratch main checkout, with gh stood in for.

setup() {
    load helpers
    ROOT="$BATS_TEST_DIRNAME/../.."
    NIGHTLY="$ROOT/scripts/lab-farm-nightly.sh"
    T="$BATS_TEST_TMPDIR"
    export LAB_NIGHTLY_DIR="$T/state" LAB_NIGHTLY_REPO="$T/repo" LAB_NIGHTLY_ENV="$T/env"
    export LAB_NIGHTLY_GIT="$T/mock/git" LAB_NIGHTLY_MAKE="$T/mock/make" LAB_NIGHTLY_DOCKER="$T/mock/docker"
    export CALLS="$T/calls" FAKE_SHA=0123456789abcdef0123456789abcdef01234567
    # The gate's own tests run with the machine's real tools: the stand-ins below live in
    # $T/mock, which only the nightly's PATH puts first.
    REAL_PATH=$PATH
    : >"$CALLS"
    mkdir -p "$T/mock" "$T/repo/.git" "$T/repo/config" "$T/src/scripts/lab-farm" "$T/src/config"
    cp "$ROOT/config/perf_budgets.json" "$T/repo/config/"
    cp "$ROOT/config/perf_budgets.json" "$T/src/config/"
    cp "$ROOT/scripts/lab-farm/claim-via-gate.sh" "$ROOT/scripts/lab-farm/gate-ssh.sh" "$T/src/scripts/lab-farm/"
    printf 'LAB_NIGHTLY_GATE=gate.invalid\nHELIX_K1C_PASSWORD=pw\n' >"$T/env"
    chmod 600 "$T/env"

    cat >"$T/mock/git" <<'SH'
#!/bin/bash
echo "git $*" >>"$CALLS"
[ "$1" = -C ] && shift 2
case "$1" in
    clone) mkdir -p "$3/.git" ;;
    fetch) [ -z "${FAKE_FETCH_FAIL:-}" ] ;;
    rev-parse) echo "$FAKE_SHA" ;;
    archive) tar -C "$BATS_TEST_TMPDIR/src" -cf - scripts config ;;
esac
SH
    # FAKE_MAKE_FAIL: the target that fails.
    cat >"$T/mock/make" <<'SH'
#!/bin/bash
shift 2
echo "make $*" >>"$CALLS"
[ "$1" = "${FAKE_MAKE_FAIL:-}" ] && { echo "error: compiler said no"; exit 2; }
exit 0
SH
    printf '#!/bin/sh\n[ -z "${FAKE_DOCKER_DOWN:-}" ]\n' >"$T/mock/docker"
    # ssh-keygen -F: known unless FAKE_HOST_UNKNOWN; the name it was asked for is kept.
    printf '#!/bin/sh\necho "$2" >"$CALLS.keygen"\n[ -z "${FAKE_HOST_UNKNOWN:-}" ]\n' >"$T/mock/ssh-keygen"
    # ssh: every call logged; a report's body kept, one file per report. FAKE_GATE_REFUSES=1
    # answers the first report 126, as the gate does a body it refuses.
    cat >"$T/mock/ssh" <<'SH'
#!/bin/bash
# ssh -G: what the ssh config resolves the destination to (FAKE_SSH_PORT, default 22).
[ "$1" = -G ] && { printf 'user u\nhostname gate-host.invalid\nport %s\n' "${FAKE_SSH_PORT:-22}"; exit 0; }
for last; do :; done
echo "ssh $*" >>"$CALLS"
if [ "$last" = report-1910 ]; then
    n=$(ls "$BATS_TEST_TMPDIR"/report.* 2>/dev/null | wc -l)
    cat >"$BATS_TEST_TMPDIR/report.$n"
    [ -n "${FAKE_GATE_REFUSES:-}" ] && [ "$n" = 0 ] && exit 126
fi
exit 0
SH
    # The frozen runner: FAKE_VERDICTS is "device:VERDICT:reason" entries split by "|".
    cat >"$T/src/scripts/lab-farm.sh" <<'SH'
#!/bin/bash
echo "lab-farm cwd=$PWD claim=$HELIX_CLAIM state=$LAB_STATE $*" >>"$CALLS"
echo "lab-farm PATH=$PATH" >>"$CALLS"
out=""; while [ $# -gt 0 ]; do [ "$1" = --out ] && out=$2; shift; done
mkdir -p "$out"
: >"$out/verdicts.tsv"
IFS='|' read -r -a vs <<<"${FAKE_VERDICTS-k1c:PASS:every screen passed}"
for v in "${vs[@]}"; do
    IFS=: read -r d verdict reason <<<"$v"
    printf '2026-12-04T03:10:00Z\t%s\t%s\t%s\thelix-screen 1.1.0\t%s\t-\tdev-feature build\n' \
        "$d" "$verdict" "$reason" "$FAKE_SHA" >>"$out/verdicts.tsv"
    jq -cn --arg d "$d" --arg v "$verdict" '{device: $d, verdict: $v}' >>"$LAB_RESULTS"
    mkdir -p "$out/$d/walk"
    [ "$verdict" = FAIL ] && printf 'home\tPASS\t\nsettings-row_sound\tFAIL\tclick refused\n' >"$out/$d/walk/summary.tsv"
done
exit "${FAKE_FARM_RC:-0}"
SH
    chmod +x "$T/mock/"* "$T/src/scripts/lab-farm.sh"
    export PATH="$T/mock:$PATH"
}

# --- the gate ---------------------------------------------------------------------------------

# A scratch main checkout holding the gate and helix-claim, installed from its HEAD into
# $GATE_DIR; its claim store is $MAIN/.helix-claims.
install_gate() {
    MAIN="$T/main" GATE_DIR="$T/libexec/helix-lab-gate"
    mkdir -p "$MAIN/scripts/lab-farm"
    cp "$ROOT/scripts/helix-claim" "$MAIN/scripts/"
    cp "$ROOT/scripts/lab-farm/thelio-gate.sh" "$ROOT/scripts/lab-farm/install-thelio-gate.sh" "$MAIN/scripts/lab-farm/"
    PATH=$REAL_PATH git -C "$MAIN" init -q
    PATH=$REAL_PATH git -C "$MAIN" -c user.name=t -c user.email=t@t.invalid add -A
    PATH=$REAL_PATH git -C "$MAIN" -c user.name=t -c user.email=t@t.invalid commit -qm gate
    cat >"$T/gh" <<'SH'
#!/bin/bash
[ "$1" = --version ] && { [ -z "${FAKE_GH_BROKEN:-}" ]; exit; }
echo "gh $*" >>"$CALLS"
cat >"$BATS_TEST_TMPDIR/gh.body"
SH
    chmod +x "$T/gh"
    PATH=$REAL_PATH run "$MAIN/scripts/lab-farm/install-thelio-gate.sh" 10.9.8.7 --commit HEAD --dest "$GATE_DIR" --gh "$T/gh"
    [ "$status" -eq 0 ]
    INSTALL_OUT=$output
    export HELIX_GATE_LOG="$T/gate.log"
    mkdir -p "$T/home"
}

# The gate as sshd runs it: a forced command whose working directory is the home, not a
# checkout.
gate() { (cd "$T/home" && PATH=$REAL_PATH SSH_ORIGINAL_COMMAND="$1" exec "$GATE_DIR/thelio-gate.sh"); }

teardown() {
    [ -n "${GATE_DIR:-}" ] && chmod -R u+w "$GATE_DIR" 2>/dev/null
    return 0
}

@test "the installer copies the gate and helix-claim out of the tree, read-only, summed, and prints a restricted key line" {
    install_gate
    [ "$(stat -c %a "$GATE_DIR")" = 500 ]
    [ "$(stat -c %a "$GATE_DIR/thelio-gate.sh")" = 500 ]
    [ "$(stat -c %a "$GATE_DIR/gate.conf")" = 400 ]
    (cd "$GATE_DIR" && sha256sum --strict -c SHA256SUMS)
    grep -qx "HELIX_GATE_CLAIM_DIR=$(cd "$MAIN" && pwd)/.helix-claims" "$GATE_DIR/gate.conf"
    contains "restrict,command=\"$GATE_DIR/thelio-gate.sh\",from=\"10.9.8.7\" " "$INSTALL_OUT"
}

@test "the installer wants a commit it can name, a dest sshd can run, and a gh that answers, kept as given" {
    install_gate
    inst="$MAIN/scripts/lab-farm/install-thelio-gate.sh"
    # No --commit: origin/main, and this checkout has no origin.
    PATH=$REAL_PATH run "$inst" 10.9.8.7 --dest "$T/other" --gh "$T/gh"
    [ "$status" -eq 2 ]
    contains "fetching origin/main failed; pass --commit" "$output"
    PATH=$REAL_PATH run "$inst" 10.9.8.7 --commit HEAD --dest "$T/with space" --gh "$T/gh"
    [ "$status" -eq 2 ]
    [ ! -e "$T/with space" ]
    FAKE_GH_BROKEN=1 PATH=$REAL_PATH run "$inst" 10.9.8.7 --commit HEAD --dest "$T/other" --gh "$T/gh"
    [ "$status" -eq 2 ]
    contains "--version failed" "$output"
    ln -s "$T/gh" "$T/gh-link"
    PATH=$REAL_PATH run "$inst" 10.9.8.7 --commit HEAD --dest "$T/other" --gh "$T/gh-link"
    [ "$status" -eq 0 ]
    grep -qx "HELIX_GATE_GH=$T/gh-link" "$T/other/gate.conf"
    chmod -R u+w "$T/other"
}

@test "a claim taken through the gate lands in the main checkout's store, owned by no process, and stays LIVE" {
    install_gate
    run gate "claim take device:k1c lab-smoke --note root@rig, Moonraker http://rig:7125 --pid 4242"
    [ "$status" -eq 0 ]
    f="$MAIN/.helix-claims/device_k1c.json"
    [ -f "$f" ]
    [ ! -e "$T/home/.helix-claims" ]
    [ "$(jq -r '.pid, .pid_start' "$f" | paste -sd, -)" = "," ]
    [ "$(jq -r .note "$f")" = "root@rig, Moonraker http://rig:7125 [helix-dev nightly]" ]
    run gate "claim check device:k1c"
    [ "$status" -eq 1 ]
    contains "LIVE" "$output"
    run gate "claim take device:k1c lab-smoke"
    [ "$status" -eq 1 ]
    contains "REFUSED: already claimed" "$output"
    run gate "claim release device:k1c"
    [ "$status" -eq 0 ]
    [ ! -e "$f" ]
}

@test "the gate releases no claim the nightly did not take" {
    install_gate
    PATH=$REAL_PATH HELIX_CLAIM_DIR="$MAIN/.helix-claims" "$MAIN/scripts/helix-claim" take device:k1c lab-smoke --no-pid --note "a session is on it"
    run gate "claim release device:k1c"
    [ "$status" -eq 126 ]
    [ -f "$MAIN/.helix-claims/device_k1c.json" ]
}

@test "a changed installed file stops the gate" {
    install_gate
    chmod u+w "$GATE_DIR" "$GATE_DIR/gate.conf"
    echo "HELIX_GATE_CLAIM_DIR=/tmp" >>"$GATE_DIR/gate.conf"
    run gate "claim check device:k1c"
    [ "$status" -eq 126 ]
    contains "do not match SHA256SUMS" "$output"
}

@test "the gate posts a clean report body to #1910 and nowhere else" {
    install_gate
    run gate report-1910 <<<"k1c FAIL: walk failed at settings, runs/20261204T031000Z/out/k1c/"
    [ "$status" -eq 0 ]
    grep -qxF "gh issue comment 1910 --repo prestonbrown/helixscreen --body-file -" "$CALLS"
    [ "$(cat "$T/gh.body")" = "k1c FAIL: walk failed at settings, runs/20261204T031000Z/out/k1c/" ]
}

@test "every other command shape is refused with 126, run nowhere, and logged with a time" {
    install_gate
    n=0
    while IFS= read -r cmd; do
        run gate "$cmd"
        [ "$status" -eq 126 ] || { echo "allowed: $cmd"; false; }
        n=$((n + 1))
    done <<'EOF'

ls
sh -c id
gh issue comment 1910
claim take device:x; rm -rf /
claim take device:k1c lab-smoke && id
claim take device:k1c lab-smoke | id
claim take device:K1C lab-smoke
claim take device:../k1c lab-smoke
claim take printer:k1c lab-smoke
claim take device:k1c Lab;smoke
claim take device:k1c lab-smoke --note $(id)
claim take device:k1c lab-smoke --note `id`
claim take device:k1c lab-smoke --note it's
claim take device:k1c lab-smoke --pid 12x
claim take device:k1c lab-smoke --force
claim release device:k1c --force
claim check device:k1c extra
claim nuke device:k1c
report-1910 --repo other/repo
EOF
    run gate $'claim check device:k1c\nid'
    [ "$status" -eq 126 ]
    [ ! -s "$CALLS" ]
    [ ! -d "$MAIN/.helix-claims" ] || [ -z "$(ls "$MAIN/.helix-claims")" ]
    [ "$(grep -c REFUSED "$T/gate.log")" -eq $((n + 1)) ]
    grep -qE '^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:]{8}[-+][0-9]{4} REFUSED \(not an allowed command\): ls$' "$T/gate.log"
}

@test "a report naming an account, address, local host or credential, an empty one or one over the byte cap is refused" {
    install_gate
    while IFS= read -r body; do
        run gate report-1910 <<<"$body"
        [ "$status" -eq 126 ] || { echo "posted: $body"; false; }
    done <<'EOF'
reached 192.168.1.42 at last
ssh root@k1c failed
mail me @ home
moonraker [fe80::1]:7125
moonraker fe80::1 down
host 2001:db8:1:2 down
host 2001:0:0:0:0:0:0:1 down
zeus.local did not answer
token ghp_abcdefghijklmnop
token github_pat_11AAAA
sha 0123456789abcdef0123456789abcdef
blob QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVphYmNkZWZn
EOF
    run gate report-1910 </dev/null
    [ "$status" -eq 126 ]
    # 60 two-byte characters, in a UTF-8 locale: 120 bytes over a 100-byte cap.
    LC_ALL=C.UTF-8 HELIX_GATE_MAX_BODY=100 run gate report-1910 < <(for _ in $(seq 60); do printf 'é'; done)
    [ "$status" -eq 126 ]
    HELIX_GATE_MAX_BODY=100 run gate report-1910 < <(for _ in $(seq 33); do printf 'ok '; done)
    [ "$status" -eq 0 ]
    [ "$(grep -c '^gh ' "$CALLS")" -eq 1 ]
}

@test "the gate log keeps each command short and printable, and keeps only its newest part" {
    install_gate
    for _ in $(seq 1000); do printf '%070d\n' 0; done >"$T/gate.log"
    run gate "nope $(head -c 300 /dev/zero | tr '\000' y)"
    [ "$status" -eq 126 ]
    [ "$(wc -c <"$T/gate.log")" -le 32768 ]
    last=$(tail -n 1 "$T/gate.log")
    [ "${#last}" -le 240 ]
    contains "REFUSED (not an allowed command): nope yyy" "$last"
}

# --- the nightly ------------------------------------------------------------------------------

@test "a pass builds each platform's payload, runs the frozen runner from the clone, records, and posts nothing" {
    mkdir -p "$T/state"; echo '{"device":"old"}' >"$T/state/results.jsonl"
    FAKE_VERDICTS="k1c:PASS:every screen passed|ad5m:PASS:ok|cc1:SKIPPED:offline" run "$NIGHTLY"
    [ "$status" -eq 0 ]
    # A payload right after its own build: ad5m and cc1 share build/armv7.
    [ "$(grep '^make ' "$CALLS")" = "$(printf '%s\n' 'make reset-patches' 'make mips-docker' 'make lab-payload LAB_PLATFORM=mips' \
        'make ad5m-docker' 'make lab-payload LAB_PLATFORM=ad5m' 'make cc1-docker' 'make lab-payload LAB_PLATFORM=cc1')" ]
    grep -q "^git -C $T/repo checkout -f -q --detach origin/main$" "$CALLS"
    # The forced submodule update leaves the last apply's record behind; the reset that
    # clears it comes right after, before any build reads it.
    grep -A1 "^git -C $T/repo submodule update --init --recursive --force$" "$CALLS" | tail -n 1 |
        grep -qx 'make reset-patches'
    grep -q "^git -C $T/repo archive $FAKE_SHA scripts config moonraker-plugin$" "$CALLS"
    run_dir=$(ls -d "$T/state/runs/"*)
    grep -qF "lab-farm cwd=$T/repo claim=$run_dir/runner/scripts/lab-farm/claim-via-gate.sh state=$T/state --devices ad5m,ad5x,c5pro,cc1,k1c --out $run_dir/out --payload-dir $T/repo/build/lab $FAKE_SHA" "$CALLS"
    grep -qF "lab-farm PATH=$HOME/bin:$HOME/.local/bin:" "$CALLS"
    # The gate's host key is looked up under the name ssh resolves the destination to.
    [ "$(cat "$CALLS.keygen")" = gate-host.invalid ]
    [ "$(head -n 1 "$T/state/results.jsonl")" = '{"device":"old"}' ]
    [ "$(wc -l <"$T/state/results.jsonl")" -eq 4 ]
    refute_grep "report-1910" "$CALLS"
}

@test "the claim wrapper reaches the gate with the host key pinned and the caller's pid left behind" {
    printf 'LAB_NIGHTLY_GATE_KNOWN_HOSTS=%s\n' "$T/gate_known" >>"$T/env"
    set -a; . "$T/env"; set +a
    run "$ROOT/scripts/lab-farm/claim-via-gate.sh" take device:k1c lab-smoke --note "root@rig, x'y" --pid 77
    [ "$status" -eq 0 ]
    line=$(grep '^ssh ' "$CALLS")
    contains "-o BatchMode=yes" "$line"
    contains "-o StrictHostKeyChecking=yes" "$line"
    contains "-o UserKnownHostsFile=$T/gate_known" "$line"
    contains "gate.invalid claim take device:k1c lab-smoke --note root@rig, x y" "$line"
    lacks " 77" "$line"
    run "$ROOT/scripts/lab-farm/claim-via-gate.sh" release-if-owned-by 77 device:k1c
    [ "$(grep '^ssh ' "$CALLS" | tail -n 1 | sed 's/.* gate.invalid //')" = "claim release device:k1c" ]
}

@test "failed devices post one scrubbed comment naming each device, verdict, reason, step, commit and artifacts" {
    FAKE_VERDICTS="k1c:FAIL:walk failed: settings-row_sound: no opener (root@192.168.1.5, 10.0.0.1,10.0.0.2, seen at 10.0.0.3.)|cc1:RESTORE-FAILED:stage at /home/someone/x [fe80::2] zeus.local|ad5m:PASS:ok|ad5x:NOT-A-PASS:the staged app never answered ping" \
        FAKE_FARM_RC=5 run "$NIGHTLY"
    [ "$status" -eq 5 ]
    [ "$(grep -c "report-1910" "$CALLS")" -eq 1 ]
    body=$(cat "$T/report.0")
    contains "**k1c** FAIL: walk failed: settings-row_sound: no opener (<host>, <address>,<address>, seen at <address>.)" "$body"
    contains "first failing step: settings-row_sound: click refused" "$body"
    contains "**cc1** RESTORE-FAILED: stage at ~/x <address> <local>" "$body"
    contains "**ad5x** NOT-A-PASS: the staged app never answered ping" "$body"
    contains "at ${FAKE_SHA:0:12} (lab-farm exit 5)" "$body"
    contains "artifacts: runs/" "$body"
    lacks "**ad5m**" "$body"
    lacks "$FAKE_SHA" "$body"
    ! grep -Eq '@|[0-9]{1,3}(\.[0-9]{1,3}){3}|\.local' <<<"$body"
}

@test "a night where nothing ran, or every device was skipped, is reported" {
    FAKE_VERDICTS="k1c:SKIPPED:unreachable over ssh|ad5m:SKIPPED:quarantined" FAKE_FARM_RC=3 run "$NIGHTLY"
    [ "$status" -eq 3 ]
    [ "$(grep -c "report-1910" "$CALLS")" -eq 1 ]
    contains "no device ran: k1c SKIPPED: unreachable over ssh; ad5m SKIPPED: quarantined" "$(cat "$T/report.0")"

    : >"$CALLS"; rm -f "$T"/report.*
    FAKE_VERDICTS="" FAKE_FARM_RC=2 run "$NIGHTLY"
    [ "$(grep -c "report-1910" "$CALLS")" -eq 1 ]
    contains "(lab-farm exit 2)" "$(cat "$T/report.0")"
}

@test "a report the gate refuses is replaced by the fixed one" {
    FAKE_GATE_REFUSES=1 FAKE_VERDICTS="k1c:FAIL:walk failed" FAKE_FARM_RC=1 run "$NIGHTLY"
    [ "$(grep -c "report-1910" "$CALLS")" -eq 2 ]
    contains "a report was refused by the gate; see runs/" "$(cat "$T/report.1")"
}

@test "a failed build is recorded and reported once by its log's name, and the other platforms' devices still run" {
    FAKE_MAKE_FAIL=cc1-docker run "$NIGHTLY"
    [ "$status" -eq 0 ]
    [ "$(grep -c "report-1910" "$CALLS")" -eq 1 ]
    contains "the payload build failed for cc1" "$(cat "$T/report.0")"
    contains "build-cc1.log" "$(cat "$T/report.0")"
    lacks "compiler said no" "$(cat "$T/report.0")"
    # Slurped: jq 1.6's -e takes its status from the last input line alone.
    jq -se 'any(.[]; .device == "cc1" and .verdict == "BUILD-FAILED")' "$T/state/results.jsonl"
    grep -q "^lab-farm .* --devices ad5m,ad5x,c5pro,k1c " "$CALLS"
}

@test "no docker or a failed fetch is reported once, runs nothing and exits 4" {
    FAKE_DOCKER_DOWN=1 run "$NIGHTLY"
    [ "$status" -eq 4 ]
    [ "$(grep -c "report-1910" "$CALLS")" -eq 1 ]
    contains "docker is not available" "$(cat "$T/report.0")"
    refute_grep "^git \|^make \|^lab-farm" "$CALLS"

    : >"$CALLS"; rm -f "$T"/report.*
    FAKE_FETCH_FAIL=1 run "$NIGHTLY"
    [ "$status" -eq 4 ]
    [ "$(grep -c "report-1910" "$CALLS")" -eq 1 ]
    refute_grep "^make \|^lab-farm" "$CALLS"
}

@test "a failed patch reset stops the run before any build and reports it once" {
    FAKE_MAKE_FAIL=reset-patches run "$NIGHTLY"
    [ "$status" -eq 4 ]
    [ "$(grep -c "report-1910" "$CALLS")" -eq 1 ]
    contains "resetting the submodule patches failed" "$(cat "$T/report.0")"
    [ "$(grep '^make ' "$CALLS")" = 'make reset-patches' ]
    refute_grep "^lab-farm" "$CALLS"
}

@test "a second run while one holds the lock exits 3 and touches nothing" {
    mkdir -p "$T/state"
    exec 8>"$T/state/lock"
    flock -n 8
    run "$NIGHTLY"
    exec 8>&-
    [ "$status" -eq 3 ]
    [ ! -s "$CALLS" ]
}

@test "an env file others can read, one that names no gate, or an unknown gate host key stops the run first" {
    chmod 640 "$T/env"
    run "$NIGHTLY"
    [ "$status" -eq 2 ]
    contains "readable by no one else (mode 640)" "$output"
    chmod 600 "$T/env"
    FAKE_HOST_UNKNOWN=1 run "$NIGHTLY"
    [ "$status" -eq 2 ]
    contains "the gate's host key is not known" "$output"
    # A port other than 22 is looked up as [host]:port.
    FAKE_SSH_PORT=2222 FAKE_HOST_UNKNOWN=1 run "$NIGHTLY"
    [ "$(cat "$CALLS.keygen")" = "[gate-host.invalid]:2222" ]
    echo 'HELIX_K1C_PASSWORD=pw' >"$T/env"
    run "$NIGHTLY"
    [ "$status" -eq 2 ]
    contains "sets no LAB_NIGHTLY_GATE" "$output"
    [ ! -s "$CALLS" ]
}

@test "a runner failure after a device passed reaches the comment through its run-level row" {
    FAKE_VERDICTS="k1c:PASS:every screen passed|-:NOT-A-PASS:the runner failed (exit 1) at line 1858: lf_release" \
        FAKE_FARM_RC=2 run "$NIGHTLY"
    [ "$status" -eq 2 ]
    [ "$(grep -c "report-1910" "$CALLS")" -eq 1 ]
    contains "- **-** NOT-A-PASS: the runner failed (exit 1) at line 1858: lf_release" "$(cat "$T/report.0")"
}
