#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for scripts/version-compare.sh — the semver precedence CI consults
# before it moves a channel manifest forward.
#
# The ordering cases are not written here. They live in
# tests/fixtures/version_precedence.txt, in ascending precedence order, and this
# file asserts the whole i<j matrix over that corpus; tests/unit/test_version.cpp
# asserts the same corpus for the in-app comparator. A case added to the corpus
# therefore fails whichever of the two disagrees, which is the only thing keeping
# one rule written in two languages from drifting.
#
# What is written here is everything a list of versions cannot express: equality
# with itself, build metadata being ignored, and a malformed version producing an
# error rather than a verdict. That last one is the trap the exit contract exists
# for — a caller reads 0 as "the same release, safe to republish".

load helpers

SCRIPT="scripts/version-compare.sh"
CORPUS="tests/fixtures/version_precedence.txt"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
}

# The corpus, comments and blank lines stripped, in ascending precedence order.
corpus() {
    sed -e 's/#.*//' -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//' "$CORPUS" \
        | grep -v '^$'
}

# mechanics

# the corpus

@test "every ordered pair of corpus versions ranks as the corpus says" {
    local -a v
    # A version never contains whitespace, so plain word splitting is the split.
    v=( $(corpus) )
    local n=${#v[@]}
    [ "$n" -ge 10 ] || fail "corpus holds $n versions; expected the full ladder"

    local i=0 j want got problems=""
    while [ "$i" -lt "$n" ]; do
        j=0
        while [ "$j" -lt "$n" ]; do
            want=0
            if [ "$i" -lt "$j" ]; then want=-1; fi
            if [ "$i" -gt "$j" ]; then want=1; fi

            if ! got=$("$SCRIPT" "${v[$i]}" "${v[$j]}" 2>&1); then
                problems="$problems
${v[$i]} vs ${v[$j]}: comparator failed: $got"
            elif [ "$got" != "$want" ]; then
                problems="$problems
${v[$i]} vs ${v[$j]}: want $want, got $got"
            fi
            j=$((j + 1))
        done
        i=$((i + 1))
    done

    [ -z "$problems" ] || fail "pairs that disagree with $CORPUS:$problems"
}

# named precedence rules

# build metadata

# malformed input

@test "every malformed spelling is rejected in both argument positions" {
    # A comparator that validates only its first argument answers confidently
    # about a string it never parsed.
    local bad out problems=""
    for bad in 1.1 1.1.0.0 v1.1.0 1.1.0- 1.1.0-beta. 1.1.0+ 01.1.0 1.1.0-beta.01 \
               1.1.0-beta+ 1.1.0+be+ta 1.0.x abc 1..0; do
        if out=$("$SCRIPT" "$bad" 1.1.0 2>&1); then
            problems="$problems
first='$bad' answered '$out'"
        fi
        if out=$("$SCRIPT" 1.1.0 "$bad" 2>&1); then
            problems="$problems
second='$bad' answered '$out'"
        fi
    done

    [ -z "$problems" ] || fail "malformed versions that produced a verdict:$problems"
}

# CI wiring

@test "release.yml and recover-r2.yml publish only to the channels the guard keeps" {
    run python3 - <<'PY2'
import yaml
bad = []
for wf, job, before in ((".github/workflows/release.yml", "upload-r2",
                         "steps.channels.outputs.channels"),
                        (".github/workflows/recover-r2.yml", "recover",
                         "steps.meta.outputs.channels")):
    steps = yaml.safe_load(open(wf))["jobs"][job]["steps"]
    names = [s.get("name") for s in steps]
    if "Guard against channel downgrade" not in names:
        bad.append(f"{wf}: no guard step")
        continue
    gi = names.index("Guard against channel downgrade")
    guard = steps[gi]
    if guard.get("id") != "guard" or "scripts/channel-upload-guard.sh" not in guard.get("run", "") \
            or "--declared" not in guard.get("run", ""):
        bad.append(f"{wf}: the guard step does not run channel-upload-guard.sh with --declared")
    for step in steps[gi + 1:]:
        val = str((step.get("env") or {}).get("UPLOAD_CHANNELS", ""))
        if val and "steps.guard.outputs.channels" not in val:
            bad.append(f"{wf}/{step.get('name')}: publishes to {val}, not the guard's channels")
        if before in str(step.get("env") or {}):
            bad.append(f"{wf}/{step.get('name')}: reads the unguarded channel list")
print("\n".join(bad))
raise SystemExit(1 if bad else 0)
PY2
    [ "$status" -eq 0 ] || echo "$output"
    [ "$status" -eq 0 ]
}

# the guard's behaviour
#
# scripts/channel-upload-guard.sh, with curl stubbed to serve a chosen manifest
# version per channel.

GUARD="scripts/channel-upload-guard.sh"

# Put a curl on PATH that answers each CHANNEL=V argument: a version is served
# as {"version": V} with 200, @500 answers HTTP 500, @timeout times out, @garbage
# serves a body that is not JSON, @empty answers 200 and writes nothing, and a
# channel given nothing answers 404. It
# honours the guard's -o FILE and -w '%{http_code}'.
stub_manifests() {
    mkdir -p "$BATS_TEST_TMPDIR/bin" "$BATS_TEST_TMPDIR/served"
    rm -f "$BATS_TEST_TMPDIR/served/"*
    local pair
    for pair in "$@"; do
        printf '%s\n' "${pair#*=}" > "$BATS_TEST_TMPDIR/served/${pair%%=*}"
    done
    cat > "$BATS_TEST_TMPDIR/bin/curl" <<EOF
#!/bin/sh
out=/dev/null
while [ \$# -gt 0 ]; do
    case "\$1" in
        -o) out="\$2"; shift 2 ;;
        -w|--max-time) shift 2 ;;
        -*) shift ;;
        *) url="\$1"; shift ;;
    esac
done
channel=\$(basename "\$(dirname "\$url")")
f="$BATS_TEST_TMPDIR/served/\$channel"
if [ ! -f "\$f" ]; then printf '404'; exit 0; fi
case "\$(cat "\$f")" in
    @500) printf '500' ;;
    @timeout) printf '000'; exit 28 ;;
    @garbage) printf '<html>' > "\$out"; printf '200' ;;
    @empty) printf '200' ;;
    *) printf '{"version":"%s"}\n' "\$(cat "\$f")" > "\$out"; printf '200' ;;
esac
EOF
    chmod +x "$BATS_TEST_TMPDIR/bin/curl"
    export PATH="$BATS_TEST_TMPDIR/bin:$PATH"
}

# $1 = version the channel serves ("" for no manifest), $2 = version being
# published, $3 = ALLOW_CHANNEL_DOWNGRADE, $4 = channels (default "beta"), the
# first of them declared.
run_guard() {
    local channels="${4:-beta}" ch
    local pairs=()
    if [ -n "$1" ]; then
        for ch in $channels; do pairs+=("$ch=$1"); done
    fi
    stub_manifests "${pairs[@]}"
    run env ALLOW_DOWNGRADE="$3" "$GUARD" --version "$2" --declared "${channels%% *}" \
        --channels "$channels" --base-url "https://example.invalid/"
}

# $1 = version published, $2 = declared channel, $3 = channels, then CHANNEL=V
# pairs for what each serves.
run_guard_served() {
    local version="$1" declared="$2" channels="$3"
    shift 3
    stub_manifests "$@"
    run env ALLOW_DOWNGRADE="${ALLOW:-}" GITHUB_OUTPUT="$BATS_TEST_TMPDIR/out" "$GUARD" \
        --version "$version" --declared "$declared" --channels "$channels" \
        --base-url "https://example.invalid/"
}

require_jq() {
    if ! command -v jq &>/dev/null; then
        skip "jq not installed"
    fi
}

@test "the guard blocks a hotfix that would strand a channel on a newer beta" {
    require_jq
    run_guard "1.1.0-beta.2" "1.0.99" ""
    [ "$status" -eq 1 ]
    contains "BACKWARD" "$output"
}

@test "an absent manifest is nothing to downgrade" {
    require_jq
    run_guard "" "1.1.0-beta.1" ""
    [ "$status" -eq 0 ]
    contains "nothing to downgrade" "$output"
}

@test "an unparseable served version fails the guard rather than passing it" {
    require_jq
    run_guard "1.1.0.beta.1" "1.1.0-beta.2" ""
    [ "$status" -eq 1 ]
    contains "cannot order" "$output"
}

@test "a stable release reaches a beta manifest it moves forward" {
    # prestonbrown/helixscreen#2205: the beta fleet on 1.1.0 is offered 1.1.1.
    require_jq
    run_guard_served "1.1.1" stable "stable beta" stable=1.1.0 beta=1.1.0
    [ "$status" -eq 0 ]
    contains "channels=stable beta" "$output"
    [ "$(cat "$BATS_TEST_TMPDIR/out")" = "channels=stable beta" ]
}

@test "a stable release skips a beta manifest already ahead, and still publishes stable" {
    require_jq
    run_guard_served "1.1.2" stable "stable beta" stable=1.1.1 beta=1.2.0-beta.1
    [ "$status" -eq 0 ]
    contains "beta already serves the newer 1.2.0-beta.1" "$output"
    [ "$(cat "$BATS_TEST_TMPDIR/out")" = "channels=stable" ]
}

@test "ALLOW_CHANNEL_DOWNGRADE never moves a following channel backward" {
    require_jq
    ALLOW=true run_guard_served "1.1.2" stable "stable beta" stable=1.1.3 beta=1.2.0-beta.1
    [ "$status" -eq 0 ]
    [ "$(cat "$BATS_TEST_TMPDIR/out")" = "channels=stable" ]
}

@test "the declared channel moving backward fails though its followers move forward" {
    require_jq
    run_guard_served "1.1.2" stable "stable beta" stable=1.1.3 beta=1.1.0
    [ "$status" -eq 1 ]
    contains "stable currently serves 1.1.3" "$output"
    [ ! -s "$BATS_TEST_TMPDIR/out" ]
}

@test "an unreadable declared manifest fails the run, override or not" {
    require_jq
    local how
    for how in @500 @timeout @garbage; do
        ALLOW=true run_guard_served "1.1.2" stable "stable beta" stable=$how beta=1.1.1
        [ "$status" -eq 1 ] || fail "$how: exit $status"
        contains "cannot tell whether publishing 1.1.2 moves it backward" "$output"
        [ ! -s "$BATS_TEST_TMPDIR/out" ] || fail "$how wrote $(cat "$BATS_TEST_TMPDIR/out")"
    done
}

@test "an unreadable following manifest is dropped, and stable still publishes" {
    # A transient R2 failure during a 1.2 beta cycle must not let a 1.1.x stable
    # release overwrite beta/manifest.json backward.
    require_jq
    local how
    for how in @500 @timeout @garbage; do
        ALLOW=true run_guard_served "1.1.2" stable "stable beta" stable=1.1.1 beta=$how
        [ "$status" -eq 0 ] || fail "$how: exit $status"
        contains "::warning::beta" "$output"
        [ "$(cat "$BATS_TEST_TMPDIR/out")" = "channels=stable" ] || fail "$how kept beta"
        rm -f "$BATS_TEST_TMPDIR/out"
    done
}

@test "a following channel answering 200 with no body is dropped, not read as the last manifest" {
    require_jq
    run_guard_served "1.1.2" stable "stable beta" stable=1.1.1 beta=@empty
    [ "$status" -eq 0 ]
    contains "beta/manifest.json names no version" "$output"
    [ "$(cat "$BATS_TEST_TMPDIR/out")" = "channels=stable" ]
}

@test "an unorderable following version is dropped, even with the override" {
    require_jq
    ALLOW=true run_guard_served "1.1.2" stable "stable beta" stable=1.1.1 beta=1.2.0.beta.1
    [ "$status" -eq 0 ]
    contains "cannot order 1.1.2 against the served 1.2.0.beta.1" "$output"
    [ "$(cat "$BATS_TEST_TMPDIR/out")" = "channels=stable" ]
}

@test "the guard refuses a declared channel missing from the list" {
    run "$GUARD" --version 1.1.2 --declared stable --channels "beta" --base-url "https://x/"
    [ "$status" -eq 2 ]
    contains "not among" "$output"
}

# --sort
#
# The ordering cases still are not written here. A shuffle of the corpus has to
# come back in the corpus's own order, so --sort is asserted against the same
# ladder as the pairwise mode and cannot drift from it.

corpus_versions() {
    sed -e 's/#.*//' -e 's/[[:space:]]*$//' "$CORPUS" | grep -v '^$'
}

@test "--sort returns a shuffled corpus to its own order" {
    local expected shuffled got seed
    expected="$(corpus_versions)"

    for seed in 1 2 3 4 5; do
        shuffled="$(echo "$expected" | shuf --random-source=<(yes "$seed"))"
        got="$(echo "$shuffled" | bash "$SCRIPT" --sort)"
        [ "$got" = "$expected" ] || {
            echo "seed $seed produced:"; echo "$got"
            fail "--sort did not reproduce the corpus order"
        }
    done
}

@test "--sort refuses the whole list when one version is unrankable" {
    run bash -c "printf '1.1.0\nnot-a-version\n1.0.0\n' | bash '$SCRIPT' --sort"
    [ "$status" -eq 1 ]
    # No partial ordering may reach stdout: callers prune with head -n -N.
    [[ "$output" != *"1.0.0"$'\n'* ]] || fail "emitted a partial order: $output"
}

