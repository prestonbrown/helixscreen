#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for symbol extraction CI workflow
# Split from test_symbol_extraction.bats for parallel execution.

load helpers

# Overridable so these gates can be proven to FIRE against hand-broken copies.
YML="${HELIX_TEST_RELEASE_YML:-.github/workflows/release.yml}"
CROSS_MK="${HELIX_TEST_CROSS_MK:-mk/cross.mk}"

yml_code() {
    grep -vE '^[[:space:]]*#' "$YML"
}

# Platforms the release workflow builds, from the plan job's matrix.
ci_platforms() {
    release_matrix_platforms "$YML" | LC_ALL=C sort -u
}

make_platforms() {
    release_targets "$CROSS_MK" \
        | sed -e 's/^release-//' \
        | grep -vxE "$CI_EXEMPT" \
        | LC_ALL=C sort -u
}

CI_EXEMPT=''

@test "release.yml build matrix and mk/cross.mk agree on the platform set" {
    [ -f "$YML" ]

    local ci mk
    ci=$(ci_platforms)
    mk=$(make_platforms)

    [ -n "$ci" ] || fail "could not parse the platform matrix out of $YML"
    [ -n "$mk" ] || fail "could not parse release-* targets out of $CROSS_MK"

    local only_ci only_mk
    only_ci=$(LC_ALL=C comm -23 <(printf '%s\n' "$ci") <(printf '%s\n' "$mk"))
    only_mk=$(LC_ALL=C comm -13 <(printf '%s\n' "$ci") <(printf '%s\n' "$mk"))

    [ -z "$only_ci" ] || fail "release.yml builds platforms mk/cross.mk cannot package: $(echo $only_ci)"
    [ -z "$only_mk" ] || fail "mk/cross.mk packages platforms release.yml never builds: $(echo $only_mk)
(if that is deliberate, add it to CI_EXEMPT with the reason)"
}

@test "release.yml uploads symbol maps to R2" {
    yml_code \
        | sed -e :a -e '/\\$/N; s/\\\n[[:space:]]*/ /; ta' \
        | grep -qE '(s3cp|aws s3 cp)[^#]*s3://[^"]*/\$\{R2_PREFIX\}symbols/v\$\{RELEASE_VERSION\}/\$\{platform\}\.sym\.zst'
}
