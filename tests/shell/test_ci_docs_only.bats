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
    for job in compile-ubuntu build-macos build-android link-aux-binaries; do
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
