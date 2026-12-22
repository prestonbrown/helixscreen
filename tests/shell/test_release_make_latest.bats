#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for scripts/release-make-latest.sh, which decides whether a release
# becomes GitHub's "latest". Moonraker's stable channel installs whatever
# releases/latest names, downgrades included (helixscreen#2147), so "latest"
# must never move backwards.

load helpers

SCRIPT="scripts/release-make-latest.sh"
WORKFLOW=".github/workflows/release.yml"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
}

@test "latest moves forward only, ranked by semver, and never to a prerelease" {
    local row tag pre latest want
    # tag | prerelease | current latest ("-" passes no argument) | verdict
    for row in "v1.1.0|false|v1.0.10|true" "v1.0.11|false|v1.1.0|false" \
        "v1.1.0|false|v1.1.0|true" "v1.1.0|false||true" "v1.1.0|false|-|true" \
        "v1.2.0-beta.1|true|v1.1.0|false" "v1.2.0-beta.1|true||false" \
        "v1.0.10|false|v1.0.9|true" "v1.1.0|false|v1.1.0-rc.4|true"; do
        IFS='|' read -r tag pre latest want <<< "$row"
        if [ "$latest" = - ]; then run "$SCRIPT" "$tag" "$pre"; else run "$SCRIPT" "$tag" "$pre" "$latest"; fi
        [ "$status" -eq 0 ] && [ "$output" = "$want" ] || { echo "row $row: got $status '$output'"; return 1; }
    done
}

@test "a latest tag that cannot be ranked is an error, not a verdict" {
    run "$SCRIPT" v1.1.0 false nightly
    [ "$status" -ne 0 ]
    [[ "$output" != "true" && "$output" != "false" ]]
}

@test "the release and publish steps take make_latest from the decision" {
    grep -q 'scripts/release-make-latest.sh' "$WORKFLOW"
    grep -qE '^ +make_latest: \$\{\{ steps\.latest\.outputs\.make_latest \}\}' "$WORKFLOW"
    grep -qE -- '--latest="\$MAKE_LATEST"' "$WORKFLOW"
}

@test "nothing public happens before the release-signing approval" {
    run python3 - "$WORKFLOW" <<'PY'
import sys, yaml
jobs = yaml.safe_load(open(sys.argv[1]))["jobs"]
problems = []
create = [s for s in jobs["release"]["steps"] if "softprops/action-gh-release" in str(s.get("uses", ""))]
if not create or create[0]["with"].get("draft") is not True:
    problems.append("Create Release does not leave a draft")
if "upload-r2" not in (jobs["publish-release"].get("needs") or []):
    problems.append("publish-release does not wait on upload-r2")
for job in ("verify-release-assets", "publish-android", "notify-website"):
    if "publish-release" not in (jobs[job].get("needs") or []):
        problems.append(job + " does not wait on publish-release")
if any("Discord" in str(s.get("name", "")) for s in jobs["release"]["steps"]):
    problems.append("Create Release still posts to Discord")
for p in problems:
    print(p, file=sys.stderr)
sys.exit(1 if problems else 0)
PY
    [ "$status" -eq 0 ]
}
