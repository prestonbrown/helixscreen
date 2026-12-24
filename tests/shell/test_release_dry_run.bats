#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# release.yml dry-run mode: a workflow_dispatch must build and upload everything
# while publishing nothing. The guard lint below reads the

load helpers

YML="${HELIX_TEST_RELEASE_YML:-.github/workflows/release.yml}"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
}

@test "RELEASE_MODE is publish only for a tag push" {
    run python3 - "$YML" <<'PY'
import re, sys, yaml
with open(sys.argv[1]) as fh:
    expr = yaml.safe_load(fh)["env"]["RELEASE_MODE"]
inner = re.fullmatch(r"\$\{\{(.*)\}\}", expr.strip()).group(1)
# Translate the GitHub expression into Python, whose and/or return operands
# the same way. An unknown term is a NameError, so a rewrite fails here
# instead of passing unexamined.
py = (inner.replace("startsWith(github.ref, 'refs/tags/v')", "is_tag")
           .replace("github.event_name == 'push'", "is_push")
           .replace("&&", " and ").replace("||", " or ").replace("!", " not "))
cases = [
    # is_tag, is_push, expected
    (True,  True,  "publish"),   # tag push
    (True,  False, "dryrun"),    # dispatch on a tag
    (False, False, "dryrun"),    # dispatch on a branch
    (False, True,  "dryrun"),    # branch push (not a trigger, but never publish)
]
bad = []
for is_tag, is_push, want in cases:
    got = eval(py, {}, dict(is_tag=is_tag, is_push=is_push))
    if got != want:
        bad.append(f"tag={is_tag} push={is_push}: {got!r}, want {want!r}")
print("\n".join(bad))
sys.exit(1 if bad else 0)
PY
    [ "$status" -eq 0 ] || fail "$output"
}

lint_publish_guards() {
    python3 - "$1" <<'PY'
import re, sys, yaml
with open(sys.argv[1]) as fh:
    jobs = yaml.safe_load(fh)["jobs"]

PUBLISH_ACTIONS = ("softprops/action-gh-release", "r0adkll/upload-google-play",
                   "peter-evans/repository-dispatch")
MUTATING = [r"\bs3api\b", r"\bwrangler\b", r"\brclone\b", r"\bgh\s+release\b",
            r"\bgh\s+api\b.*\s(-X|--method)\b",
            r"\bcurl\b.*\s(-X|--request)\s*['\"]?(POST|PUT|DELETE|PATCH)\b",
            r"\bdocker\s+(push|login)\b", r"\baltool\b(?!.*--validate-app\b)",
            r"\baltool\b.*--upload"]
SIGNING = {("build-android", "Materialize upload keystore"),
           ("build-android", "Build Android APKs (release)"),
           ("build-android", "Build Android AAB (release)"),
           ("ios-config", "Check the iOS signing secrets"),
           ("build-ios", "Install the signing certificate and provisioning profile"),
           ("upload-r2", "Generate and sign channel manifests"),
           ("build-ios", "Validate the IPA with App Store Connect")}
STEP_GATE = "env.RELEASE_MODE == 'publish'"
JOB_GATE = "needs.plan.outputs.mode == 'publish'"
PREFIX_ASSERT = '[[ "$R2_PREFIX" == dry-run/?*/ ]]'
PREFIX_ENV = "${{ needs.plan.outputs.r2_prefix }}"

def r2_prefixed(job, run):
    paths = re.findall(r"s3://[^\s\"']*", run)
    return (PREFIX_ASSERT in run and paths
            and all(p.startswith("s3://${R2_BUCKET}/${R2_PREFIX}") for p in paths)
            and (job.get("env") or {}).get("R2_PREFIX") == PREFIX_ENV)

bad = []
for jname, job in jobs.items():
    if "secrets." in yaml.safe_dump(job.get("env") or {}):
        bad.append(f"{jname}: job-level env hands a secret to every step")
    if JOB_GATE in str(job.get("if", "")):
        continue
    for step in job.get("steps", []):
        if STEP_GATE in str(step.get("if", "")):
            continue
        name = step.get("name", "?")
        where = f"{jname} / {name}"
        # Join backslash continuations so a multi-line curl is one line.
        run = re.sub(r"\\\n\s*", " ", step.get("run", ""))
        if step.get("uses", "").startswith(PUBLISH_ACTIONS):
            bad.append(f"{where}: publishing action without a publish gate")
        for pat in MUTATING:
            if re.search(pat, run):
                bad.append(f"{where}: mutating call /{pat}/ without a publish gate")
        uses_secret = "secrets." in yaml.safe_dump(step)
        if "s3://" in run or "aws s3" in run:
            if not r2_prefixed(job, run):
                bad.append(f"{where}: R2 access not confined to an asserted dry-run R2_PREFIX")
        elif uses_secret and (jname, name) not in SIGNING:
            bad.append(f"{where}: uses a secret without a publish gate")
print("\n".join(bad))
sys.exit(1 if bad else 0)
PY
}

@test "every step using a secret or publishing is gated on publish or allowlisted" {
    run lint_publish_guards "$YML"
    [ "$status" -eq 0 ] || fail "$output"
}

@test "the guard lint fires on every ungated publish, secret, mutating call and unprefixed R2 write" {
    local broken="$BATS_TEST_TMPDIR/release.yml" want
    sed -e "/name: Create GitHub Release/{n;/RELEASE_MODE == 'publish'/d}" \
        -e 's|s3://${R2_BUCKET}/${R2_PREFIX}install.sh|s3://${R2_BUCKET}/install.sh|' "$YML" |
        awk '{ print }
         /^      run: make test-shell( |$)/ {
             print "    - name: Planted secret"
             print "      env:"
             print "        TOKEN: ${{ secrets.SOME_TOKEN }}"
             print "      run: echo \"$TOKEN\" > /dev/null"
             print "    - name: Planted curl"
             print "      run: |"
             print "        curl -s \\"
             print "          -X DELETE https://example.invalid/x"
             print "    - name: Planted rclone"
             print "      run: rclone copy a b"
             print "    - name: Planted docker push"
             print "      run: docker push example.invalid/x:1"
             print "    - name: Planted altool upload"
             print "      run: xcrun altool --upload-app --type ios --file a.ipa"
             print "    - name: Planted upload beside validate"
             print "      run: xcrun altool --validate-app --upload-package a.pkg"
             print "    - name: Planted altool notarize"
             print "      run: xcrun altool --notarize-app --file a.zip"
             print "    - name: Planted altool validate"
             print "      run: xcrun altool --validate-app --type ios --file a.ipa"
         }' > "$broken"
    run lint_publish_guards "$broken"
    [ "$status" -ne 0 ]
    for want in "Create GitHub Release: publishing action without a publish gate" \
        "Upload artifacts and manifests to R2: R2 access not confined" \
        "validate-shell / Planted secret: uses a secret without a publish gate" \
        "validate-shell / Planted curl: mutating call" \
        "validate-shell / Planted rclone: mutating call" \
        "validate-shell / Planted docker push: mutating call" \
        "validate-shell / Planted altool upload: mutating call" \
        "validate-shell / Planted upload beside validate: mutating call" \
        "validate-shell / Planted altool notarize: mutating call"; do
        [[ "$output" == *"$want"* ]] || { echo "row $want: not in: $output"; return 1; }
    done
    [[ "$output" != *"Planted altool validate:"* ]] || fail "$output"
}

VERSION=0.0.0-dryrun.42
BASE=https://cdn.example.invalid/dry-run/42/

# A consistent artifact + R2 prefix for pi, x86 and the two armv7 printers on channels
# beta and dev.
make_fixture() {
    ART="$BATS_TEST_TMPDIR/art" R2="$BATS_TEST_TMPDIR/r2"
    REL="$R2/releases/v$VERSION"
    mkdir -p "$ART" "$REL" "$R2/beta" "$R2/dev"
    local p
    for p in pi x86 ad5m cc1; do
        echo "$p zip" > "$ART/helixscreen-$p.zip"
    done
    echo '#!/bin/sh' > "$ART/install.sh"
    cp "$ART"/*.zip "$REL/"
    cp "$ART/install.sh" "$REL/install.sh"
    CH="beta dev"
    scripts/generate-manifest.sh --version "$VERSION" --tag "v$VERSION" --notes n \
        --dir "$REL" --base-url "${BASE}releases/v$VERSION" \
        --output "$R2/beta/manifest.json" >/dev/null
    cp "$R2/beta/manifest.json" "$R2/dev/manifest.json"
    echo sig > "$R2/beta/manifest.json.minisig"
    echo sig > "$R2/beta/manifest.json.pqsig"
    echo sig > "$R2/dev/manifest.json.minisig"
    echo sig > "$R2/dev/manifest.json.pqsig"
}

verify() {
    run scripts/verify-dry-run-release.sh --artifact "$ART" --r2 "$R2" --base-url "$BASE" \
        --version "$VERSION" --platforms "pi x86 armv7" --channels "$CH"
}

# Adds an ESP32 board's three files to the release and regenerates the manifests.
add_esp32() {
    local f
    for f in "" -main -storage; do
        echo "esp$f" > "$REL/helixscreen-esp32-ktouch$f-v$VERSION$([ -z "$f" ] && echo .zip || echo .bin)"
    done
    scripts/generate-manifest.sh --version "$VERSION" --tag "v$VERSION" --notes n \
        --dir "$REL" --base-url "${BASE}releases/v$VERSION" \
        --output "$R2/beta/manifest.json" >/dev/null
    cp "$R2/beta/manifest.json" "$R2/dev/manifest.json"
}

@test "verifier passes a consistent dry run and names each way a broken one fails" {
    command -v jq >/dev/null || skip "jq not installed"
    local row damage code want
    # what is done to a consistent fixture | exit status | what the verifier says
    for row in \
        ":|0|beta -> releases/v$VERSION/helixscreen-x86.zip" \
        'echo p > $ART/helix-print-plugin.tar.gz; echo p > $REL/helix-print-plugin.tar.gz|0|' \
        'echo t > $ART/helixscreen-pi.tar.gz|1|a release ships no tarball: $ART/helixscreen-pi.tar.gz' \
        'echo p > $REL/helix-print-plugin.tar.gz; echo t > $REL/helixscreen-pi.tar.gz|1|a release ships no tarball: $REL/helixscreen-pi.tar.gz' \
        'echo x >> $REL/install.sh|1|releases/v$VERSION/install.sh differs' \
        'cp $ART/install.sh $R2/|1|root install.sh uploaded by a release that is not published to stable' \
        'cp -r $R2/beta $R2/stable; CH=stable|1|FAIL: install.sh missing from R2' \
        'cp -r $R2/beta $R2/stable; CH=stable; cp $ART/install.sh $R2/|0|ok: install.sh identical' \
        'sed -i s,/dry-run/42/releases,/releases, $R2/dev/manifest.json|1|dev manifest points outside the dry-run prefix' \
        'echo x >> $REL/helixscreen-pi.zip|1|sha256 for ${BASE}releases/v$VERSION/helixscreen-pi.zip' \
        'add_esp32|0|beta -> releases/v$VERSION/helixscreen-esp32-ktouch-storage-v$VERSION.bin' \
        'add_esp32; echo x >> $REL/helixscreen-esp32-ktouch-main-v$VERSION.bin|1|sha256 for ${BASE}releases/v$VERSION/helixscreen-esp32-ktouch-main-v$VERSION.bin' \
        'rm $R2/dev/manifest.json.minisig|1|dev/manifest.json.minisig missing from R2' \
        'rm $R2/dev/manifest.json.pqsig|1|dev/manifest.json.pqsig missing from R2' \
        'rm $REL/helixscreen-x86.zip|1|x86 zip in $REL missing' \
        'rm $REL/helixscreen-cc1.zip|1|cc1 zip in $REL missing'; do
        IFS='|' read -r damage code want <<< "$row"
        rm -rf "$BATS_TEST_TMPDIR/art" "$BATS_TEST_TMPDIR/r2"
        make_fixture
        eval "$damage"
        eval "want=\"$want\""
        verify
        [ "$status" -eq "$code" ] && [[ "$output" == *"$want"* ]] \
            || { echo "row $row: status $status: $output"; return 1; }
    done
}

# upload-symbols' "Flatten symbol files" step, run against a download laid out
# the way actions/download-artifact leaves it.
flatten_symbols() {
    python3 - "$YML" > "$BATS_TEST_TMPDIR/flatten.sh" <<'PY'
import sys, yaml
with open(sys.argv[1]) as fh:
    steps = yaml.safe_load(fh)["jobs"]["upload-symbols"]["steps"]
print(next(s["run"] for s in steps if s.get("name") == "Flatten symbol files"))
PY
    local script="$BATS_TEST_TMPDIR/flatten.sh"
    cd "$BATS_TEST_TMPDIR/ws" || return 1
    run env PLATFORMS="$1" bash -e "$script"
    cd - >/dev/null || return 1
}

# plant DIR: an x86-style artifact (drm + fbdev under a shared build/ root)
plant_dual() {
    mkdir -p "$1/x86/bin" "$1/x86-fbdev/bin"
    touch "$1/x86/bin/helix-screen.sym" "$1/x86/bin/helix-screen.debug" \
          "$1/x86-fbdev/bin/helix-screen.sym" "$1/x86-fbdev/bin/helix-screen.debug"
}

@test "symbol flattening handles per-artifact directories from the full matrix" {
    local ws="$BATS_TEST_TMPDIR/ws"
    mkdir -p "$ws/artifacts/symbols-ad5m"
    plant_dual "$ws/artifacts/symbols-x86"
    touch "$ws/artifacts/symbols-ad5m/helix-screen.sym" "$ws/artifacts/symbols-ad5m/helix-screen.debug"
    flatten_symbols "x86 ad5m"
    [ "$status" -eq 0 ] || fail "$output"
    local f
    for f in x86.sym x86-fbdev.sym ad5m.sym ad5m.debug; do
        [ -f "$ws/symbol-files/$f" ] || fail "missing $f: $output"
    done
}

# Evaluates publish-ios's `if:` for one channel, with every other job succeeded
# unless a second argument names one that failed.
testflight_uploads_for_channel() {
    python3 - "$YML" "$1" "${2:-}" <<'PY'
import re, sys, yaml
cond = yaml.safe_load(open(sys.argv[1]))["jobs"]["publish-ios"]["if"]
expr = cond.strip()
expr = re.sub(r"^\$\{\{|\}\}$", "", expr).strip()
expr = expr.replace("!cancelled()", "True")
expr = expr.replace("needs.release.outputs.channel", repr(sys.argv[2]))
expr = expr.replace("needs.plan.outputs.mode", "'publish'")
failed = sys.argv[3]
expr = re.sub(r"needs\.([\w-]+)\.(result|outputs\.configured)",
              lambda m: "'true'" if m.group(2) != "result"
              else ("'failure'" if m.group(1) == failed else "'success'"), expr)
expr = expr.replace("&&", " and ").replace("||", " or ")
sys.exit(0 if eval(expr) else 1)
PY
}

@test "a stable or beta release uploads to TestFlight, a dev alpha does not" {
    local row channel failed want got
    for row in "stable||0" "beta||0" "dev||1" "beta|publish-release|1" "beta|build-ios|1"; do
        IFS='|' read -r channel failed want <<< "$row"
        got=0
        testflight_uploads_for_channel "$channel" "$failed" || got=1
        [ "$got" = "$want" ] || { echo "row $row: got $got"; return 1; }
    done
}

@test "the release bucket's write token is read only inside a signing environment, and only main's warm jobs write a toolchain cache" {
    run python3 - <<'PY'
import glob, yaml
bad = []
for path in glob.glob(".github/workflows/*.yml"):
    jobs = yaml.safe_load(open(path)).get("jobs") or {}
    for jname, job in jobs.items():
        text = yaml.safe_dump(job)
        env = str(job.get("environment", ""))
        if "type=gha" in text or "--cache-to" in text or ("TOOLCHAIN_CACHE_WRITE" in text and not path.endswith(("ccache-warm.yml", "toolchain-warm.yml"))):
            bad.append(f"{path}:{jname}: a toolchain cache write outside the main warm workflows")
        if "secrets.R2_ACCESS_KEY_ID" in text and "release-signing" not in env:
            bad.append(f"{path}:{jname}: reads the release R2 token outside a signing environment")
        if jname == "dry-run-verify" and ("secrets.R2_ACCESS_KEY_ID" in text
                                          or "helixscreen-releases" in text):
            bad.append(f"{path}:{jname}: a dry run names the release bucket or its token")
        if "secrets.R2_SCRATCH_ACCESS_KEY_ID" in text and "helixscreen-releases" in text \
                and "publish" not in text:
            bad.append(f"{path}:{jname}: scratch token beside the release bucket in no publish gate")
print("\n".join(bad))
raise SystemExit(1 if bad else 0)
PY
    [ "$status" -eq 0 ] || { echo "$output"; false; }
}

@test "a dry run never checks what the public URL serves" {
    run python3 - <<'PY'
import yaml
jobs = yaml.safe_load(open(".github/workflows/release.yml"))["jobs"]
bad = []
BARE = "${{ vars.R2_PUBLIC_URL }}"
for jname in ("upload-r2", "dry-run-verify", "homeserver-image"):
    for step in jobs[jname]["steps"]:
        name = step.get("name", "?")
        if name == "Guard against channel downgrade":
            continue
        for key, val in (step.get("env") or {}).items():
            if str(val).strip().endswith(BARE) and "publish" not in str(val):
                bad.append(f"{jname}/{name}: {key} is the public URL in every mode")
        if BARE in str(job_env := jobs[jname].get("env") or {}):
            bad.append(f"{jname}: job env names the public URL")
        lines = step.get("run", "").split("\n")
        for i, line in enumerate(lines):
            if "curl" in line and not line.lstrip().startswith("#"):
                if not any('RELEASE_MODE" = publish' in l for l in lines[max(0, i - 3):i]):
                    bad.append(f"{jname}/{name}: curl outside a publish branch: {line.strip()}")
print("\n".join(bad))
raise SystemExit(1 if bad else 0)
PY
    [ "$status" -eq 0 ] || { echo "$output"; false; }
}
