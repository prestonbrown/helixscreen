#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/generate-whatsnew.sh, the Play Store "What's new" text. The script
# resolves paths from its own BASH_SOURCE, so each case runs a copy in a
# throwaway repo root. VERSION.txt is a prerelease unless `stable` is called.

load helpers
bats_require_minimum_version 1.5.0

SCRIPT="scripts/generate-whatsnew.sh"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    TEST_DIR="$(mktemp -d)"
    REPO="$TEST_DIR/repo"
    OUT="$TEST_DIR/whatsnew.txt"
    mkdir -p "$REPO/scripts"
    cp "$SCRIPT" "$REPO/scripts/"
    cp scripts/android-version-code.sh scripts/changelog-section.sh "$REPO/scripts/"
    printf '1.2.3-beta.1\n' > "$REPO/VERSION.txt"
}

stable() {
    printf '1.2.3\n' > "$REPO/VERSION.txt"
}

# Write android/whatsnew/<VERSION.txt>.txt from stdin.
whatsnew_file() {
    mkdir -p "$REPO/android/whatsnew"
    cat > "$REPO/android/whatsnew/$(cat "$REPO/VERSION.txt").txt"
}

teardown() {
    rm -rf "$TEST_DIR"
}

gen() {
    run bash "$REPO/scripts/generate-whatsnew.sh" "$@"
}

@test "the cap is 500 UTF-16 code units: an astral emoji counts as two" {
    # Play counts UTF-16 units. Without iconv the script counts characters.
    stable
    local row emoji ascii want text i
    for row in '0 500 accept' '0 501 reject' '250 1 reject'; do
        read -r emoji ascii want <<<"$row"
        [ "$emoji" -eq 0 ] || command -v iconv &>/dev/null || continue
        text=""
        for ((i = 0; i < emoji; i++)); do text+="🎉"; done
        for ((i = 0; i < ascii; i++)); do text+="x"; done
        printf '%s\n' "$text" | whatsnew_file
        rm -f "$OUT"
        gen "$OUT"
        if [ "$want" = accept ]; then
            # The 500 characters and one trailing newline.
            [ "$status" -eq 0 ] && [ "$(wc -c < "$OUT")" -eq 501 ]
        else
            [ "$status" -ne 0 ] && contains "501 chars" "$output" && contains "android/whatsnew/1.2.3.txt" "$output" && [ ! -e "$OUT" ]
        fi || { echo "row: $row"; echo "$output"; return 1; }
    done
}

# android/whatsnew/<version>.txt

@test "the whatsnew file is emitted verbatim and the changelog is not read" {
    stable
    cat > "$REPO/CHANGELOG.md" <<'EOF'
# Changelog

## [1.2.3] - 2026-08-15

This paragraph is written for somebody reading the repository and has no
business appearing in the Play Store listing at all.
EOF
    whatsnew_file <<'EOF'
Filament runout recovery now resumes the print by itself.
Bed mesh calibration shows live probe progress.
EOF
    gen "$OUT"
    [ "$status" -eq 0 ]
    contains "android/whatsnew/1.2.3.txt" "$output"

    local expected
    expected="Filament runout recovery now resumes the print by itself.
Bed mesh calibration shows live probe progress."
    [ "$(cat "$OUT")" = "$expected" ]
    refute_grep 'repository' "$OUT"
}

@test "with no whatsnew file a stable release fails and a prerelease uses the changelog" {
    cat > "$REPO/CHANGELOG.md" <<'EOF'
# Changelog

## [1.2.3-beta.1] - 2026-08-15

Filament runout recovery resumes the print by itself now.

## [1.2.3] - 2026-08-15

- A changelog entry that must not be distilled for Play.
EOF
    run --separate-stderr bash "$REPO/scripts/generate-whatsnew.sh" "$OUT"
    [ "$status" -eq 0 ]
    [ "$(cat "$OUT")" = "Filament runout recovery resumes the print by itself now." ]
    contains "note: no android/whatsnew/1.2.3-beta.1.txt" "$stderr"
    lacks "note:" "$output"

    stable
    rm -f "$OUT"
    gen "$OUT"
    [ "$status" -ne 0 ]
    contains "android/whatsnew/1.2.3.txt is missing" "$output"
    refute test -e "$OUT"
}

# Fallback: markdown-stripped section, truncated on a boundary

@test "wrapped prose is cut at a sentence end, not mid-clause" {
    # The last sentence end (413) comes before the last line break (492) inside
    # the first 500 characters.
    cat > "$REPO/CHANGELOG.md" <<'EOF'
# Changelog

## [1.2.3-beta.1] - 2026-08-15

The release notes open with a long hard-wrapped paragraph of prose that
was written for somebody reading the repository, not for somebody
standing in the Play Store with a five hundred character budget, and it
runs on well past that budget before it reaches anything resembling a
natural stopping point. The wrapping falls wherever the column ran out
rather than where a sentence ended, which is exactly the trap. Several
more clauses follow here so that the paragraph comfortably exceeds the
limit and the truncation logic has to make a real choice about where to
stop cutting the text off.

## [1.2.2] - 2026-08-01

- old
EOF
    gen "$OUT"
    [ "$status" -eq 0 ]

    local expected
    expected="The release notes open with a long hard-wrapped paragraph of prose that
was written for somebody reading the repository, not for somebody
standing in the Play Store with a five hundred character budget, and it
runs on well past that budget before it reaches anything resembling a
natural stopping point. The wrapping falls wherever the column ran out
rather than where a sentence ended, which is exactly the trap."
    if [ "$(cat "$OUT")" != "$expected" ]; then
        echo "expected:" >&2; printf '%s\n' "$expected" >&2
        echo "actual:" >&2; cat "$OUT" >&2
        return 1
    fi

}

@test "with no argument it writes the versionCode-derived fastlane path" {
    # release.yml reads this exact path back to upload it; a rename here is
    # invisible until the Play publish step cannot find the file.
    cat > "$REPO/CHANGELOG.md" <<'EOF'
# Changelog

## [1.2.3-beta.1] - 2026-08-15

- Something happened.
EOF
    local code expected
    code="$("$REPO/scripts/android-version-code.sh" 1.2.3-beta.1)"
    expected="$REPO/android/fastlane/metadata/android/en-US/changelogs/$code.txt"
    gen
    [ "$status" -eq 0 ]
    [ -f "$expected" ]
    [ "$(cat "$expected")" = "- Something happened." ]
    [[ "$output" == *"versionCode $code"* ]]
}

# The real repo

@test "the repo's own CHANGELOG.md generates without error" {
    # The release runs this for real. A section that trips the over-length
    # guard or the missing-entry guard must be caught here, not at publish
    # time. Writes to a temp path so the tracked fastlane file is untouched.
    run bash "$SCRIPT" "$OUT"
    [ "$status" -eq 0 ]
    [ -s "$OUT" ]
    [ "$(wc -c < "$OUT")" -le 501 ]
}
