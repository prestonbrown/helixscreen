#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for scripts/version-compare.sh — the semver precedence CI consults
# before it moves a channel manifest forward.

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

GUARD="scripts/channel-upload-guard.sh"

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

@test "the guard blocks a downgrade and an unorderable served version, and passes an absent manifest" {
    require_jq
    local served version code says
    while IFS='|' read -r served version code says; do
        run_guard "$served" "$version" ""
        [ "$status" -eq "$code" ] && [[ "$output" == *"$says"* ]] || { echo "row: '$served' $version: $output"; return 1; }
    done <<'ROWS'
1.1.0-beta.2|1.0.99|1|BACKWARD
|1.1.0-beta.1|0|nothing to downgrade
1.1.0.beta.1|1.1.0-beta.2|1|cannot order
ROWS
}

@test "a stable release moves beta forward only, and fails when its own channel would go backward" {
    require_jq
    local allow version stable beta code channels says
    while IFS='|' read -r allow version stable beta code channels says; do
        rm -f "$BATS_TEST_TMPDIR/out"
        ALLOW="$allow" run_guard_served "$version" stable "stable beta" "stable=$stable" "beta=$beta"
        [ "$status" -eq "$code" ] && [[ "$output" == *"$says"* ]] &&
            [ "$(cat "$BATS_TEST_TMPDIR/out" 2>/dev/null)" = "${channels:+channels=$channels}" ] ||
            { echo "row: $version over $stable/$beta allow=$allow: $status $output"; return 1; }
    done <<'ROWS'
|1.1.1|1.1.0|1.1.0|0|stable beta|channels=stable beta
|1.1.2|1.1.1|1.2.0-beta.1|0|stable|beta already serves the newer 1.2.0-beta.1
true|1.1.2|1.1.3|1.2.0-beta.1|0|stable|
|1.1.2|1.1.3|1.1.0|1||stable currently serves 1.1.3
ROWS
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

@test "a following manifest that cannot be read or ordered is dropped, and stable still publishes" {
    # A transient R2 failure in a 1.2 beta cycle must not let a 1.1.x stable
    # release overwrite beta/manifest.json backward, override or not.
    require_jq
    local beta says
    while IFS='|' read -r beta says; do
        rm -f "$BATS_TEST_TMPDIR/out"
        ALLOW=true run_guard_served "1.1.2" stable "stable beta" stable=1.1.1 "beta=$beta"
        [ "$status" -eq 0 ] && [[ "$output" == *"$says"* ]] && [ "$(cat "$BATS_TEST_TMPDIR/out")" = "channels=stable" ] ||
            { echo "row: $beta: $status $output"; return 1; }
    done <<'ROWS'
@500|::warning::beta
@timeout|::warning::beta
@garbage|::warning::beta
@empty|beta/manifest.json names no version
1.2.0.beta.1|cannot order 1.1.2 against the served 1.2.0.beta.1
ROWS
}

@test "the guard refuses a declared channel missing from the list" {
    run "$GUARD" --version 1.1.2 --declared stable --channels "beta" --base-url "https://x/"
    [ "$status" -eq 2 ]
    contains "not among" "$output"
}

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
