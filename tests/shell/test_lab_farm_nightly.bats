#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# The unattended lab farm (#1910): scripts/lab-farm-nightly.sh with git, make, ssh and the
# frozen lab-farm.sh stood in for, and the thelio gate it reports and claims through.

setup() {
    load helpers
    ROOT="$BATS_TEST_DIRNAME/../.."
    NIGHTLY="$ROOT/scripts/lab-farm-nightly.sh"
    GATE="$ROOT/scripts/lab-farm/thelio-gate.sh"
    T="$BATS_TEST_TMPDIR"
    export LAB_NIGHTLY_DIR="$T/state" LAB_NIGHTLY_REPO="$T/repo" LAB_NIGHTLY_ENV="$T/env"
    export LAB_NIGHTLY_GIT="$T/bin/git" LAB_NIGHTLY_MAKE="$T/bin/make"
    export CALLS="$T/calls" FAKE_SHA=0123456789abcdef0123456789abcdef01234567
    : >"$CALLS"
    mkdir -p "$T/bin" "$T/repo/.git" "$T/repo/config" "$T/src/scripts/lab-farm" "$T/src/config"
    cp "$ROOT/config/perf_budgets.json" "$T/repo/config/"
    cp "$ROOT/config/perf_budgets.json" "$T/src/config/"
    cp "$ROOT/scripts/lab-farm/claim-via-gate.sh" "$T/src/scripts/lab-farm/"
    printf 'LAB_NIGHTLY_GATE=gate.invalid\nHELIX_K1C_PASSWORD=pw\n' >"$T/env"
    chmod 600 "$T/env"

    cat >"$T/bin/git" <<'SH'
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
    cat >"$T/bin/make" <<'SH'
#!/bin/bash
shift 2
echo "make $*" >>"$CALLS"
[ "$1" = "${FAKE_MAKE_FAIL:-}" ] && { echo "error: compiler said no at root@10.1.2.3"; exit 2; }
exit 0
SH
    # ssh: every call logged; a report's body kept, one file per report.
    cat >"$T/bin/ssh" <<'SH'
#!/bin/bash
for last; do :; done
echo "ssh $*" >>"$CALLS"
if [ "$last" = report-1910 ]; then
    n=$(ls "$BATS_TEST_TMPDIR"/report.* 2>/dev/null | wc -l)
    cat >"$BATS_TEST_TMPDIR/report.$n"
fi
exit 0
SH
    # The frozen runner: FAKE_VERDICTS is "device:VERDICT:reason" entries split by "|".
    cat >"$T/src/scripts/lab-farm.sh" <<'SH'
#!/bin/bash
echo "lab-farm cwd=$PWD claim=$HELIX_CLAIM state=$LAB_STATE $*" >>"$CALLS"
out=""; while [ $# -gt 0 ]; do [ "$1" = --out ] && out=$2; shift; done
mkdir -p "$out"
IFS='|' read -r -a vs <<<"${FAKE_VERDICTS:-k1c:PASS:every screen passed}"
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
    chmod +x "$T/bin/"* "$T/src/scripts/lab-farm.sh"
    export PATH="$T/bin:$PATH"

    # The gate's claim tool and gh: argv and stdin logged.
    export HELIX_GATE_CLAIM="$T/bin/helix-claim" HELIX_GATE_GH="$T/bin/gh" HELIX_GATE_LOG="$T/gate.log"
    cat >"$T/bin/helix-claim" <<'SH'
#!/bin/bash
printf 'claim' >>"$CALLS"; printf ' [%s]' "$@" >>"$CALLS"; echo >>"$CALLS"
[ "$1" = check ] && { printf '%s\n' "${FAKE_CHECK:-FREE       $2}"; exit 0; }
exit 0
SH
    cat >"$T/bin/gh" <<'SH'
#!/bin/bash
echo "gh $*" >>"$CALLS"
cat >"$BATS_TEST_TMPDIR/gh.body"
SH
    chmod +x "$T/bin/helix-claim" "$T/bin/gh"
}

gate() { SSH_ORIGINAL_COMMAND="$1" run "$GATE"; }

# --- the gate ---------------------------------------------------------------------------------

@test "the gate takes a pid-less, tagged device claim and drops the caller's pid" {
    gate "claim take device:k1c lab-smoke --note root@rig, Moonraker http://rig:7125 --pid 4242"
    [ "$status" -eq 0 ]
    grep -qxF "claim [take] [device:k1c] [lab-smoke] [--note] [root@rig, Moonraker http://rig:7125 [helix-dev nightly]]" "$CALLS"
    refute_grep "4242" "$CALLS"
    grep -q "ALLOWED claim take device:k1c lab-smoke" "$T/gate.log"
}

@test "the gate releases only a claim the nightly took, and checks any device" {
    FAKE_CHECK=$'LIVE       device:k1c   lab-smoke\n  note=root@rig [helix-dev nightly]' gate "claim release device:k1c"
    [ "$status" -eq 0 ]
    grep -qxF "claim [release] [device:k1c]" "$CALLS"

    : >"$CALLS"
    FAKE_CHECK=$'LIVE       device:k1c   lab-smoke\n  note=a session is on it' gate "claim release device:k1c"
    [ "$status" -eq 126 ]
    refute_grep "release" "$CALLS"

    gate "claim check device:ad5m"
    [ "$status" -eq 0 ]
    grep -qxF "claim [check] [device:ad5m]" "$CALLS"
}

@test "the gate posts a clean report body to #1910 and nowhere else" {
    SSH_ORIGINAL_COMMAND=report-1910 run "$GATE" <<<"k1c FAIL: walk failed at settings"
    [ "$status" -eq 0 ]
    grep -qxF "gh issue comment 1910 --repo prestonbrown/helixscreen --body-file -" "$CALLS"
    [ "$(cat "$T/gh.body")" = "k1c FAIL: walk failed at settings" ]
}

@test "every other command shape is refused with 126, run nowhere, and logged with a time" {
    while IFS= read -r cmd; do
        gate "$cmd"
        [ "$status" -eq 126 ] || { echo "allowed: $cmd"; false; }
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
    gate $'claim check device:k1c\nid'
    [ "$status" -eq 126 ]
    [ ! -s "$CALLS" ]
    [ "$(grep -c REFUSED "$T/gate.log")" -eq 21 ]
    grep -qE '^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:]{8}[-+][0-9]{4} REFUSED \(not an allowed command\): ls$' "$T/gate.log"
}

@test "a report naming an address or an account, an empty one or one over the cap is refused" {
    for body in "reached 192.168.1.42 at last" "ssh root@k1c failed" "moonraker [fe80::1]:7125" ""; do
        SSH_ORIGINAL_COMMAND=report-1910 run "$GATE" <<<"$body"
        [ "$status" -eq 126 ] || { echo "posted: $body"; false; }
    done
    SSH_ORIGINAL_COMMAND=report-1910 HELIX_GATE_MAX_BODY=100 run "$GATE" < <(head -c 101 /dev/zero | tr '\000' a)
    [ "$status" -eq 126 ]
    SSH_ORIGINAL_COMMAND=report-1910 HELIX_GATE_MAX_BODY=100 run "$GATE" < <(head -c 99 /dev/zero | tr '\000' a)
    [ "$status" -eq 0 ]
    [ "$(grep -c '^gh ' "$CALLS")" -eq 1 ]
}

# --- the nightly ------------------------------------------------------------------------------

@test "a pass builds each platform's payload, runs the frozen runner from the clone, records, and posts nothing" {
    echo '{"device":"old"}' >"$T/results.seed"
    mkdir -p "$T/state"; cp "$T/results.seed" "$T/state/results.jsonl"
    FAKE_VERDICTS="k1c:PASS:every screen passed|ad5m:PASS:ok|cc1:SKIPPED:offline" run "$NIGHTLY"
    [ "$status" -eq 0 ]
    # A payload right after its own build: ad5m and cc1 share build/armv7.
    [ "$(grep '^make ' "$CALLS")" = "$(printf '%s\n' 'make mips-docker' 'make lab-payload LAB_PLATFORM=mips' \
        'make ad5m-docker' 'make lab-payload LAB_PLATFORM=ad5m' 'make cc1-docker' 'make lab-payload LAB_PLATFORM=cc1')" ]
    grep -q "^git -C $T/repo checkout -q --detach origin/main$" "$CALLS"
    grep -q "^git -C $T/repo archive $FAKE_SHA scripts config moonraker-plugin$" "$CALLS"
    run_dir=$(ls -d "$T/state/runs/"*)
    grep -qF "lab-farm cwd=$T/repo claim=$run_dir/runner/scripts/lab-farm/claim-via-gate.sh state=$T/state --devices ad5m,ad5x,c5pro,cc1,k1c --out $run_dir/out --payload-dir $T/repo/build/lab $FAKE_SHA" "$CALLS"
    [ "$(head -n 1 "$T/state/results.jsonl")" = '{"device":"old"}' ]
    [ "$(wc -l <"$T/state/results.jsonl")" -eq 4 ]
    refute_grep "report-1910" "$CALLS"
}

@test "failed devices post one scrubbed comment naming each device, verdict, reason, step, commit and artifacts" {
    FAKE_VERDICTS="k1c:FAIL:walk failed: settings-row_sound: no opener (root@192.168.1.5)|cc1:RESTORE-FAILED:stage at /home/someone/x [fe80::2]|ad5m:PASS:ok" \
        FAKE_FARM_RC=5 run "$NIGHTLY"
    [ "$status" -eq 5 ]
    [ "$(grep -c "report-1910" "$CALLS")" -eq 1 ]
    body=$(cat "$T/report.0")
    contains "**k1c** FAIL: walk failed: settings-row_sound: no opener (<host>)" "$body"
    contains "first failing step: settings-row_sound: click refused" "$body"
    contains "**cc1** RESTORE-FAILED: stage at ~/x <address>" "$body"
    contains "$FAKE_SHA" "$body"
    contains "artifacts: helix-dev:" "$body"
    lacks "ad5m" "$body"
    ! grep -Eq '[0-9]{1,3}(\.[0-9]{1,3}){3}|[A-Za-z0-9._-]+@[A-Za-z0-9-]+' <<<"$body"
}

@test "a failed build is recorded and reported once, and the other platforms' devices still run" {
    FAKE_MAKE_FAIL=cc1-docker run "$NIGHTLY"
    [ "$status" -eq 0 ]
    [ "$(grep -c "report-1910" "$CALLS")" -eq 1 ]
    contains "the payload build failed for cc1" "$(cat "$T/report.0")"
    lacks "10.1.2.3" "$(cat "$T/report.0")"
    jq -e 'select(.device == "cc1") | .verdict == "BUILD-FAILED"' "$T/state/results.jsonl"
    grep -q "^lab-farm .* --devices ad5m,ad5x,c5pro,k1c " "$CALLS"
}

@test "a failed fetch is reported once, runs nothing and exits 4" {
    FAKE_FETCH_FAIL=1 run "$NIGHTLY"
    [ "$status" -eq 4 ]
    [ "$(grep -c "report-1910" "$CALLS")" -eq 1 ]
    refute_grep "^make \|^lab-farm" "$CALLS"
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

@test "an env file others can read, or one that names no gate, is refused before anything runs" {
    chmod 640 "$T/env"
    run "$NIGHTLY"
    [ "$status" -eq 2 ]
    contains "readable by others (mode 640)" "$output"
    chmod 600 "$T/env"
    echo 'HELIX_K1C_PASSWORD=pw' >"$T/env"
    run "$NIGHTLY"
    [ "$status" -eq 2 ]
    contains "sets no LAB_NIGHTLY_GATE" "$output"
    [ ! -s "$CALLS" ]
}
