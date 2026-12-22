#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for archive-staging filename logic in scripts/lib/installer/release.sh.
# Covers _archive_tmp_path() (the single source of truth for the staged local
# path), the _ARCHIVE_FORMAT / _ARCHIVE_VERSION / _ARCHIVE_PLATFORM globals, and
# download_release()'s versioned zip_dest/tar_dest naming. The load-bearing
# invariant these pin: the name download_release() writes to must stay identical
# to what extract_release()/use_local_tarball() read back via _archive_tmp_path(),
# and the versioned name must never leak into the fixed server-side fetch URL.

RELEASE_SH="scripts/lib/installer/release.sh"

setup() {
    source tests/shell/helpers.bash
    export GITHUB_REPO="prestonbrown/helixscreen"

    # Reset source guard so the module re-sources cleanly per test.
    unset _HELIX_RELEASE_SOURCED
    source "$RELEASE_SH"

    export TMP_DIR="$BATS_TEST_TMPDIR/tmp"
    export SUDO=""
    export CLEANUP_TMP=""
    export _R2_MANIFEST=""          # skip manifest URL parsing
    # download_release() refetches the channel manifest for its SHA256s when the
    # cache is empty (get_latest_version's copy dies in its own subshell). These
    # tests are about staged filenames, not integrity, and must not hit the
    # network — stub the refetch to "no manifest available".
    _ensure_manifest() { return 1; }
    export R2_BASE_URL="https://cdn.example"
    export HTTP_BASE_URL="http://mirror.example"
    export _DOWNLOAD_HTTP_CODE=""
    mkdir -p "$TMP_DIR"
}

# --- download_release(): globals, staged name, sync invariant ------------

# Stub the network gate. Records every fetch URL it is handed, and "wins" only
# for the extension named by $WIN_EXT (touching the dest so ls -lh succeeds).
_stub_candidate() {
    _try_download_candidate() {
        printf '%s\n' "$1" >> "$TMP_DIR/urls.log"
        case "$2" in
            *."$WIN_EXT") : > "$2"; return 0 ;;
            *) return 1 ;;
        esac
    }
}

# The version lives only in the staged local name: the server's asset name is
# fixed for the zip, and extract_release() reads back the name _archive_tmp_path() gives.
@test "download_release: stages under the versioned name it reads back, fetching the unversioned asset" {
    local plat win asked staged
    plat="$(get_release_platform ad5m)"
    while read -r win asked; do
        rm -rf "$TMP_DIR" && mkdir "$TMP_DIR"
        WIN_EXT="$win"; _stub_candidate

        download_release "$asked" ad5m

        staged="$TMP_DIR/helixscreen-${plat}-v9.9.9.$win"
        [ "$_ARCHIVE_FORMAT" = "$win" ] && [ "$_ARCHIVE_VERSION" = v9.9.9 ] &&
            [ "$_ARCHIVE_PLATFORM" = "$plat" ] || fail "$win $asked: $_ARCHIVE_FORMAT $_ARCHIVE_VERSION $_ARCHIVE_PLATFORM"
        [ -f "$staged" ] && [ "$(_archive_tmp_path)" = "$staged" ] || fail "$win $asked: not staged at $staged"
        [ "$win" = zip ] || continue
        grep -q "/helixscreen-${plat}\.zip\$" "$TMP_DIR/urls.log" || fail "$asked: $(cat "$TMP_DIR/urls.log")"
        refute_grep "helixscreen-${plat}-v9.9.9\.zip" "$TMP_DIR/urls.log"
    done <<'EOF'
tar.gz v9.9.9
zip v9.9.9
zip 9.9.9
EOF
}
