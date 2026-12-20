#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# use_local_tarball() stages `--local <archive>` under its canonical name in
# TMP_DIR, as a symlink where the filesystem allows one and as a copy where it
# does not. A relative source must still resolve: a symlink in TMP_DIR to a
# relative path would dangle.

setup() {
    source tests/shell/helpers.bash
    export GITHUB_REPO="prestonbrown/helixscreen"
    unset _HELIX_RELEASE_SOURCED
    source scripts/lib/installer/host_profile.sh
    source scripts/lib/installer/release.sh

    export TMP_DIR="$BATS_TEST_TMPDIR/tmp"
    export SUDO="" CLEANUP_TMP=""
    unset _ARCHIVE_FORMAT
    _ARCHIVE_PLATFORM="" _ARCHIVE_VERSION=""
    # What is inside the archive is validate_archive's concern, not staging's.
    validate_archive() { return 0; }
    log_info() { :; }
    log_success() { :; }
    log_error() { printf '%s\n' "$*" >&2; }

    WORK="$BATS_TEST_TMPDIR/work"
    mkdir -p "$WORK"
    printf 'payload' > "$WORK/pkg.zip"
}

staged() {
    printf '%s' "$TMP_DIR/helixscreen.zip"
}

@test "a relative source stages a readable archive" {
    cd "$WORK"
    run use_local_tarball "pkg.zip"
    [ "$status" -eq 0 ]
    [ -r "$(staged)" ]
    [ "$(cat "$(staged)")" = "payload" ]
}

@test "a relative source is staged by absolute path, so the link cannot dangle" {
    cd "$WORK"
    use_local_tarball "pkg.zip" >/dev/null
    [ -L "$(staged)" ]
    case "$(readlink "$(staged)")" in
        /*) ;;
        *) echo "link target is not absolute: $(readlink "$(staged)")" >&2; return 1 ;;
    esac
}

@test "an absolute source stages a readable archive" {
    run use_local_tarball "$WORK/pkg.zip"
    [ "$status" -eq 0 ]
    [ "$(cat "$(staged)")" = "payload" ]
}

@test "a missing source exits 1 with all three messages" {
    run use_local_tarball "$WORK/absent.zip"
    [ "$status" -eq 1 ]
    contains "Failed to stage archive at $(staged)" "$output"
    contains "absent.zip" "$output"
    contains "Check that the source file exists and the temp directory is writable." "$output"
}

@test "a failing ln falls back to a copy" {
    ln() { return 1; }
    run use_local_tarball "$WORK/pkg.zip"
    [ "$status" -eq 0 ]
    [ -r "$(staged)" ]
    [ ! -L "$(staged)" ]
    [ "$(cat "$(staged)")" = "payload" ]
}

@test "restaging over an earlier staged archive replaces it" {
    printf 'old' > "$WORK/older.zip"
    use_local_tarball "$WORK/older.zip" >/dev/null
    use_local_tarball "$WORK/pkg.zip" >/dev/null
    [ "$(cat "$(staged)")" = "payload" ]
}

@test "an archive that already is the staging file, spelled differently, is kept" {
    mkdir -p "$TMP_DIR"
    printf 'payload' > "$(staged)"
    cd "$TMP_DIR"
    run use_local_tarball "./helixscreen.zip"
    [ "$status" -eq 0 ]
    [ -f "$(staged)" ]
    [ "$(cat "$(staged)")" = "payload" ]
}
