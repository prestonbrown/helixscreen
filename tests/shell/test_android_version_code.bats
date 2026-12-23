#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/android-version-code.sh, the one definition of the versionCode
# packing: fixed lanes for major/minor/patch and a two-digit prerelease
# ordinal, so a prerelease sorts below its release. Android refuses a lower
# code and Play one it has seen.

SCRIPT="scripts/android-version-code.sh"

# Valid semver with no row in the ordinal table: refused rather than given an
# invented ordinal.
UNENCODABLE_FIXTURE_LINES="1.1.0-1
1.1.0-11
1.1.0-alpha.beta"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    TEST_DIR="$(mktemp -d)"
}

teardown() {
    rm -rf "$TEST_DIR"
}

# The packing: one row per ordinal band and lane edge. 1.1.0 packs its triple
# to 1001000, so its ordinals read off the last two digits. A bare stage takes
# N=0, and a release takes 99.
@test "each version packs to its versionCode" {
    local row v want got
    for row in \
        "1.2.3 100200399" \
        "1.1.0-alpha 100100000" \
        "1.1.0-alpha.29 100100029" \
        "1.1.0-beta 100100030" \
        "1.1.0-beta.29 100100059" \
        "1.1.0-rc 100100060" \
        "1.1.0-rc.29 100100089" \
        "0.999.999 99999999" \
        "20.999.999 2099999999"; do
        read -r v want <<<"$row"
        got="$("$SCRIPT" "$v")" || { echo "row: $v was refused"; return 1; }
        [ "$got" = "$want" ] || { echo "row: $v packed to $got, not $want"; return 1; }
    done
}

# The ladder the semver comparators assert against too: the updater and Play
# must agree which build is newer.

fixture_versions() {
    sed -e 's/#.*//' -e 's/[[:space:]]*$//' tests/fixtures/version_precedence.txt |
        grep -v '^$'
}

is_unencodable() {
    local candidate="$1" line
    while IFS= read -r line; do
        [ "$line" = "$candidate" ] && return 0
    done <<< "$UNENCODABLE_FIXTURE_LINES"
    return 1
}

@test "the precedence fixture packs to strictly increasing codes in file order" {
    local prev=0 v code checked=0
    while IFS= read -r v; do
        if is_unencodable "$v"; then
            continue
        fi
        code="$("$SCRIPT" "$v")"
        if [ "$code" -le "$prev" ]; then
            echo "$v packs to $code, not above the previous line's $prev" >&2
            return 1
        fi
        prev="$code"
        checked=$((checked + 1))
    done <<< "$(fixture_versions)"

    # A fixture that stopped being read, or a sed that ate every line, would
    # otherwise pass having compared nothing.
    [ "$checked" -ge 15 ]
}

# Refused versions. Gradle reads stdout into an integer, so the reason goes to
# stderr. .0 and .01 would collide with another string's code, and a field past
# its lane (minor and patch 999, major 20) would carry into the next.
@test "a version the packing cannot encode is refused, with the reason on stderr" {
    local v out
    for v in 1.1.0-gamma.1 1.1.0-1 1.1.0-11 1.1.0-alpha.beta 1.1.0-rc1 \
        1.1.0-alpha.0 1.1.0-alpha.01 1.1.0-alpha.30 1.1.0-beta.30 1.1.0-rc.30 1.1.0-rc.100 \
        0.1000.0 0.1.1000 21.0.0 1.2 1.2.3.4 1.2.x abc ""; do
        if out="$("$SCRIPT" "$v" 2>"$TEST_DIR/err")"; then
            echo "row: '$v' packed to $out"
            return 1
        fi
        [ -z "$out" ] || { echo "row: '$v' wrote to stdout: $out"; return 1; }
        grep -q "error:" "$TEST_DIR/err" || { echo "row: '$v' gave no error:"; cat "$TEST_DIR/err"; return 1; }
    done
}

@test "the repo's current VERSION.txt packs without error" {
    # A version that overflows the lanes, or carries a suffix with no ordinal,
    # must be caught here and not at release time after a 2h build.
    run "$SCRIPT"
    [ "$status" -eq 0 ]
    [[ "$output" =~ ^[0-9]+$ ]]
}

# The packing lives in one place: every consumer calls the shared script.

CONSUMERS="android/app/build.gradle
scripts/generate-whatsnew.sh
ios/CMakeLists.txt
.github/workflows/release.yml"

@test "every consumer calls the shared script" {
    local f code
    for f in $CONSUMERS; do
        grep -q 'android-version-code\.sh' "$f" || { echo "$f no longer calls $SCRIPT"; return 1; }
    done
    # release.yml reads back the file generate-whatsnew.sh names by this code.
    code="$("$SCRIPT")"
    run bash scripts/generate-whatsnew.sh "$TEST_DIR/whatsnew.txt"
    [ "$status" -eq 0 ]
    [[ "$output" == *"versionCode $code"* ]]
}

@test "publish-android uploads on the stable channel only, and can see the channel" {
    run python3 - <<'PY'
import re, sys, yaml
with open(".github/workflows/release.yml") as fh:
    jobs = yaml.safe_load(fh)["jobs"]
cond = jobs["publish-android"].get("if", "")
problems = []
if not re.search(r"needs\.release\.outputs\.channel\s*==\s*'stable'", cond):
    problems.append("publish-android if: does not require the stable channel: " + cond)
if "release" not in (jobs["publish-android"].get("needs") or []):
    problems.append("publish-android does not need the release job")
if "channel" not in (jobs["release"].get("outputs") or {}):
    problems.append("the release job declares no channel output")
print("\n".join(problems))
sys.exit(1 if problems else 0)
PY
    [ "$status" -eq 0 ] || { echo "$output"; return 1; }
}
