#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The docs-only rule build.yml skips its compile jobs by: scripts/gate_select.py
# docs-only, and the workflow wiring that applies it.

load helpers

REPO_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
SELECT="$REPO_ROOT/scripts/gate_select.py"
BUILD="$REPO_ROOT/.github/workflows/build.yml"

docs_only() { python3 "$SELECT" docs-only --changed "$1"; }

@test "pages under docs/ and documents at the repo root are docs-only" {
    [ "$(docs_only docs/devel/ARCHITECTURE.md,docs/images/user/home.png,README.md,CHANGELOG.md)" = true ]
}

@test "any code path in the push makes it a build" {
    [ "$(docs_only docs/devel/A.md,src/main.cpp)" = false ]
    [ "$(docs_only docs/devel/A.md,ui_xml/home.xml)" = false ]
    [ "$(docs_only docs/devel/A.md,.github/workflows/build.yml)" = false ]
}

@test "data and tools under docs/ are not documentation" {
    [ "$(docs_only docs/images/doc-screenshots.yml)" = false ]
    [ "$(docs_only docs/tools/gen.py)" = false ]
}

@test "a Markdown file in a source directory is not documentation here" {
    [ "$(docs_only translations/GLOSSARY.md)" = false ]
    [ "$(docs_only tests/fixtures/belt_plucks/README.md)" = false ]
    [ "$(docs_only firmware/helixscreen-esp32/components/esp_littlefs/README.md)" = false ]
}

@test "an empty change is not docs-only" {
    [ "$(docs_only '')" = false ]
}

# The jobs a docs-only push skips: each needs `changes` and tests its output
# alongside success(), since a custom `if:` drops the implicit success check.
@test "every compile and link job is gated on the docs-only verdict" {
    for job in compile-ubuntu build-macos build-ios build-android link-aux-binaries; do
        body=$(awk -v j="  $job:" '$0 == j { f = 1; next } f && /^  [a-z]/ { exit } f' "$BUILD")
        contains "changes" "$(grep -m1 '^    needs:' <<<"$body")"
        contains "success() && needs.changes.outputs.docs_only != 'true'" "$(grep -m1 '^    if:' <<<"$body")"
    done
}

@test "the shell, plugin and telemetry suites are never skipped by it" {
    for job in test-shell test-plugin-py38 test-telemetry-worker; do
        body=$(awk -v j="  $job:" '$0 == j { f = 1; next } f && /^  [a-z]/ { exit } f' "$BUILD")
        lacks "docs_only" "$body"
    done
}

@test "Build Status accepts a skipped compile job only on a docs-only push" {
    body=$(awk '$0 == "  build-status:" { f = 1; next } f && /^  [a-z]/ { exit } f' "$BUILD")
    contains 'DOCS_ONLY: ${{ needs.changes.outputs.docs_only }}' "$body"
    contains '[ "$DOCS_ONLY" = "true" ] && [ "$1" = "skipped" ]' "$body"
    # The suites that always run still have to succeed.
    contains '[ "${{ needs.test-shell.result }}" = "success" ]' "$body"
}

@test "compile-ubuntu starts beside the cheap suites, and the longer jobs wait for them" {
    needs() { awk -v j="  $1:" '$0 == j { f = 1; next } f && /^  [a-z]/ { exit } f' "$BUILD" | grep -m1 '^    needs:'; }
    [ "$(needs compile-ubuntu)" = "    needs: [changes]" ] || fail "$(needs compile-ubuntu)"
    for job in build-macos build-android link-aux-binaries; do
        contains "test-shell, test-telemetry-worker" "$(needs $job)"
    done
}

# scripts/ci-docs-only.sh: a docs-only push skips the build only over a base whose Build succeeded.
docs_push_repo() { # <docs|code>: BEFORE is a code commit, HEAD changes docs or code
    T="$BATS_TEST_TMPDIR/push"
    mkdir -p "$T/src" "$T/docs" "$T/scripts"
    cp "$SELECT" "$REPO_ROOT/scripts/catch2_shard_tests.py" "$T/scripts/"
    git -C "$T" init -q
    echo a >"$T/src/a.cpp"
    git -C "$T" add -A
    git -C "$T" -c user.email=t@t -c user.name=t commit -q -m base
    BEFORE=$(git -C "$T" rev-parse HEAD)
    if [ "$1" = docs ]; then echo p >"$T/docs/P.md"; else echo b >"$T/src/b.cpp"; fi
    git -C "$T" add -A
    git -C "$T" -c user.email=t@t -c user.name=t commit -q -m push
}

# The fake gh prints $RUNS_REPLY (the script's --jq output shape) or fails when it is "ERR".
decide() { # <reply>
    export RUNS_REPLY="$1" GITHUB_REPOSITORY=o/r
    mock_command_script fake-gh 'if [ "$RUNS_REPLY" = ERR ]; then exit 1; fi; [ -z "$RUNS_REPLY" ] || printf "%b\n" "$RUNS_REPLY"'
    GH=fake-gh run bash -c 'cd "$1" && cp "$2" scripts/ci-docs-only.sh && bash scripts/ci-docs-only.sh "$3"' _ \
        "$T" "$REPO_ROOT/scripts/ci-docs-only.sh" "$BEFORE"
}

@test "a docs-only push over a base whose Build succeeded skips the build" {
    docs_push_repo docs
    decide 'completed/success'
    [ "$output" = true ] || fail "$output"
}

@test "a docs-only push builds when the base's Build failed, was cancelled, is running or never ran" {
    docs_push_repo docs
    for reply in 'completed/failure' 'completed/cancelled' 'in_progress/' 'queued/' ''; do
        decide "$reply"
        [ "$output" = false ] || fail "reply '$reply' gave $output"
    done
}

@test "any unsuccessful Build run for the base builds, even beside a successful one" {
    docs_push_repo docs
    decide 'completed/success\ncompleted/failure'
    [ "$output" = false ] || fail "$output"
}

@test "a failing API call builds" {
    docs_push_repo docs
    decide ERR
    [ "$output" = false ] || fail "$output"
}

@test "a push that changes code builds without asking the API" {
    docs_push_repo code
    decide 'completed/success'
    [ "$output" = false ] || fail "$output"
}

@test "a new branch's all-zero before builds" {
    docs_push_repo docs
    BEFORE=0000000000000000000000000000000000000000
    decide 'completed/success'
    [ "$output" = false ] || fail "$output"
}
