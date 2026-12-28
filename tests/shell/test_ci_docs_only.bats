#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The docs-only rule build.yml skips its compile jobs by: scripts/gate_select.py
# docs-only, and the workflow wiring that applies it.

load helpers

REPO_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
SELECT="$REPO_ROOT/scripts/gate_select.py"
BUILD="$REPO_ROOT/.github/workflows/build.yml"
APPLE="$REPO_ROOT/.github/workflows/apple.yml"

docs_only() { python3 "$SELECT" docs-only --changed "$1"; }

# Documentation is a page under docs/ or a document at the repo root. Data and
# tools under docs/, and Markdown in a source directory, build.
@test "only a push of documentation alone is docs-only" {
    local row paths want
    for row in \
        "docs/devel/ARCHITECTURE.md,docs/images/user/home.png,README.md,CHANGELOG.md true" \
        "docs/devel/A.md,src/main.cpp false" \
        "docs/devel/A.md,ui_xml/home.xml false" \
        "docs/devel/A.md,.github/workflows/build.yml false" \
        "docs/images/doc-screenshots.yml false" \
        "docs/tools/gen.py false" \
        "translations/GLOSSARY.md false" \
        "tests/fixtures/belt_plucks/README.md false" \
        "firmware/helixscreen-esp32/components/esp_littlefs/README.md false" \
        " false"; do
        paths=${row% *} want=${row##* }
        [ "$(docs_only "$paths")" = "$want" ] || { echo "row: $row"; return 1; }
    done
}

# The jobs a docs-only push skips: each needs `changes` and tests its output
# alongside success(), since a custom `if:` drops the implicit success check.
@test "every compile and link job is gated on the docs-only verdict, and Build Status accepts the skip" {
    for job in compile-ubuntu build-macos build-ios build-android link-aux-binaries; do
        body=$(awk -v j="  $job:" '$0 == j { f = 1; next } f && /^  [a-z]/ { exit } f' "$BUILD" "$APPLE")
        contains "changes" "$(grep -m1 '^    needs:' <<<"$body")"
        contains "success() && needs.changes.outputs.docs_only != 'true'" "$(grep -m1 '^    if:' <<<"$body")"
    done
    # Build Status accepts a skipped compile job only on a docs-only push, and
    # the suites that always run still have to succeed.
    body=$(awk '$0 == "  build-status:" { f = 1; next } f && /^  [a-z]/ { exit } f' "$BUILD")
    contains 'DOCS_ONLY: ${{ needs.changes.outputs.docs_only }}' "$body"
    contains '[ "$DOCS_ONLY" = "true" ] && [ "$1" = "skipped" ]' "$body"
    contains '[ "${{ needs.test-shell.result }}" = "success" ]' "$body"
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

# Rows are the kind of push, the base's Build runs, and whether the build is skipped.
# A new branch has an all-zero "before".
@test "the build is skipped only for a docs-only push over a base whose every Build succeeded" {
    local row kind reply want base
    docs_push_repo docs
    base=$BEFORE
    for row in \
        'docs|completed/success|true' \
        'docs|completed/failure|false' \
        'docs|completed/cancelled|false' \
        'docs|in_progress/|false' \
        'docs|queued/|false' \
        'docs||false' \
        'docs|completed/success\ncompleted/failure|false' \
        'docs|ERR|false' \
        'new-branch|completed/success|false' \
        'code|completed/success|false'; do
        IFS='|' read -r kind reply want <<<"$row"
        BEFORE=$base
        [ "$kind" != new-branch ] || BEFORE=0000000000000000000000000000000000000000
        [ "$kind" != code ] || { rm -rf "$T"; docs_push_repo code; }
        decide "$reply"
        [ "$output" = "$want" ] || { echo "row: $row gave $output"; return 1; }
    done
}
