#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# scripts/release-gate.sh in a scratch repo, with a fake make that records its
# arguments and leaves behind what a cross build would, and a pass-through helix-claim.

load helpers

setup() {
    REPO_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
    T="$BATS_TEST_TMPDIR/repo"
    mkdir -p "$T/scripts"
    cp "$REPO_ROOT/scripts/release-gate.sh" "$REPO_ROOT/scripts/generate-whatsnew.sh" \
        "$REPO_ROOT/scripts/android-version-code.sh" "$REPO_ROOT/scripts/changelog-section.sh" \
        "$REPO_ROOT/scripts/mock_symbol_pattern.txt" \
        "$REPO_ROOT/scripts/release-channel.sh" \
        "$T/scripts/"
    cat >"$T/scripts/helix-claim" <<'CLAIM'
#!/usr/bin/env bash
while [ "$1" != "--" ]; do shift; done
shift
exec "$@"
CLAIM
    chmod +x "$T/scripts/helix-claim"
    echo 'import os, sys; sys.exit(os.environ["FAKE_BUILD"] == "toobig")' >"$T/scripts/package_size.py"
    printf '#!/usr/bin/env bash\necho "release-health ran"\n' >"$T/scripts/release-health.sh"
    chmod +x "$T/scripts/release-health.sh"
    git -C "$T" init -q
    git -C "$T" -c user.email=t@t -c user.name=t commit -q --allow-empty -m init
    echo "2.0.0" >"$T/VERSION.txt"
    echo "stable" >"$T/RELEASE_CHANNEL"
    printf '## [2.0.0] - 2026-10-07\n\n[2.0.0]: https://example/compare/v1.9.0...v2.0.0\n' >"$T/CHANGELOG.md"
    mkdir -p "$T/android/whatsnew"
    echo "Two point oh." >"$T/android/whatsnew/2.0.0.txt"

    export MAKE_ARGS_FILE="$BATS_TEST_TMPDIR/make.args"
    export FAKE_BUILD=ok
    export MAKE="$BATS_TEST_TMPDIR/fakemake"
    cat >"$MAKE" <<'FAKE'
#!/usr/bin/env bash
echo "$*" >>"$MAKE_ARGS_FILE"
target=$2
case "$target" in
    *-docker)
        [ "$FAKE_BUILD" = linkfail ] && { echo "undefined reference to \`__atomic_fetch_add_8'"; exit 2; }
        plat=${target%-docker}; plat=${plat%-all}
        bin=build/$plat/bin; mkdir -p "$bin"
        for b in helix-screen helix-splash helix-watchdog; do echo elf >"$bin/$b"; chmod +x "$bin/$b"; done
        [ "$FAKE_BUILD" = nowatchdog ] && rm "$bin/helix-watchdog"
        echo "00400000 T helix::Application::run()" >"$bin/helix-screen.sym"
        [ "$FAKE_BUILD" = mocks ] && echo "00400100 T MoonrakerClientMock::connect()" >>"$bin/helix-screen.sym"
        ;;
esac
exit 0
FAKE
    chmod +x "$MAKE"
    cd "$T" || return 1
}

@test "a clean packaged build passes every step" {
    RELEASE_GATE_TARGETS="mips pi k2" run scripts/release-gate.sh
    [ "$status" -eq 0 ] || fail "$output"
    [[ "$output" == *"RELEASE GATE: PASS"* ]] || fail "$output"
    for s in version installer release-health mips:build mips:package mips:binaries mips:no-mocks pi:size; do
        echo "$output" | grep -qE "^  PASS  $s " || fail "no PASS row for $s: $output"
    done
    grep -qx -- "--no-print-directory mips-docker HELIX_PACKAGING=1" "$MAKE_ARGS_FILE" || fail "$(cat "$MAKE_ARGS_FILE")"
    grep -qx -- "--no-print-directory release-mips" "$MAKE_ARGS_FILE" || fail "$(cat "$MAKE_ARGS_FILE")"
    grep -qx -- "--no-print-directory pi-all-docker HELIX_PACKAGING=1" "$MAKE_ARGS_FILE" || fail "$(cat "$MAKE_ARGS_FILE")"
    grep -qx -- "--no-print-directory k2-docker HELIX_PACKAGING=1" "$MAKE_ARGS_FILE" || fail "$(cat "$MAKE_ARGS_FILE")"
}

@test "a link failure fails the gate and skips the rest of that target" {
    FAKE_BUILD=linkfail run scripts/release-gate.sh heavy
    [ "$status" -ne 0 ] || fail "passed a failed link: $output"
    echo "$output" | grep -qE "^  FAIL  mips:build " || fail "$output"
    echo "$output" | grep -qE "^  SKIP  mips:package " || fail "$output"
    [[ "$output" == *"__atomic_fetch_add_8"* ]] || fail "failure output not shown: $output"
    ! grep -q release-mips "$MAKE_ARGS_FILE" || fail "packaged a failed build"
}

@test "mock symbols, a splash without its watchdog or a package over its ceiling fail the gate" {
    local build stage
    for build in "mocks mips:no-mocks" "nowatchdog mips:binaries" "toobig mips:size"; do
        read -r build stage <<< "$build"
        rm -rf build
        FAKE_BUILD=$build run scripts/release-gate.sh heavy
        [ "$status" -ne 0 ] && echo "$output" | grep -qE "^  FAIL  $stage " || { echo "row $build: $output"; return 1; }
    done
}

@test "no changelog entry, no Play Store text, an existing tag or the wrong channel each fail" {
    local damage says
    while IFS='|' read -r damage says; do
        set_release 2.0.0 stable
        git tag -d v2.0.0 >/dev/null 2>&1 || true
        eval "$damage"
        run scripts/release-gate.sh fast
        [ "$status" -ne 0 ] && [[ "$output" == *"$says"* ]] || { echo "row $damage: $output"; return 1; }
    done <<'ROWS'
echo 2.0.1 >VERSION.txt|no '## [2.0.1] - <date>' entry
rm android/whatsnew/2.0.0.txt|FAIL  whatsnew
git tag v2.0.0|tag v2.0.0 already exists
echo beta >RELEASE_CHANNEL|set RELEASE_CHANNEL to stable
ROWS
}

# A tag's channel comes from RELEASE_CHANNEL, so the version stage refuses a
# version that the declared channel would route wrongly.
set_release() {
    local v=$1 channel=$2
    echo "$v" >VERSION.txt
    echo "$channel" >RELEASE_CHANNEL
    printf '## [%s] - 2026-10-07\n\n[%s]: https://example/compare/v1.9.0...v%s\n' "$v" "$v" "$v" >CHANGELOG.md
    echo "Text." >"android/whatsnew/$v.txt"
}
