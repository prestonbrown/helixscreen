#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Release archives must not carry the build machine's uid/gid, and the installer
# must not restore ownership from an archive it extracts as root. Static checks:
# --same-owner is a no-op for a non-root extractor, so no extract test can tell.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
CROSS_MK="$WORKTREE_ROOT/mk/cross.mk"
RELEASE_SH="$WORKTREE_ROOT/scripts/lib/installer/release.sh"

setup() {
    load helpers
}

# Recipe lines only (they start with a tab; BSD grep has no \t).
_gzip_tar_recipe_lines() {
    grep -nE "^$(printf '\t').*tar .*-c[a-z]*z[a-z]*f" "$1"
}

# A tarball would carry the builder's numeric uid/gid, which root restores on
# extract. The zip the release ships records no owner that any of the
# installer's extractors (info-zip without -X, BusyBox unzip, python zipfile)
# applies, so the release must not grow a tarball again without the owner flags
# that guard it.
@test "release packaging creates no gzip tarball" {
    local offending
    offending=$(_gzip_tar_recipe_lines "$CROSS_MK" || true)
    if [ -n "$offending" ]; then
        printf 'release recipe creates a tarball:\n%s\n' "$offending" >&2
        return 1
    fi
    # The zip recipe is still there, so an empty result means no tarball rather
    # than a cross.mk this grep no longer understands.
    grep -qE "^$(printf '\t').*zip -9qr \.\./helixscreen-" "$CROSS_MK"
}

# Root extracting restores the archive's owner unless told not to. `-o` is the one
# spelling BusyBox takes; it has no --no-same-owner.
@test "installer and deploy tar extractions pass -o" {
    local offending
    offending=$({ grep -nE 'tar +-?x[a-z]*f' "$RELEASE_SH" | grep -vE 'tar +-?x[a-z]*o[a-z]*f|tar +-?xo|-o '
                  grep -n 'tar -xf -' "$CROSS_MK"; } || true)
    [ -z "$offending" ] || { printf 'extraction without -o:\n%s\n' "$offending"; return 1; }
}
