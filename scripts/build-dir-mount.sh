#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Usage: build-dir-mount.sh [TREE]
#
# A container mounts the tree and nothing else, so a build/ symlink onto another
# drive (HELIX_BUILD_ROOT, scripts/setup-worktree.sh) dangles inside it. Prints the
# symlink's real path when TREE/build is one, so callers can bind-mount it at the
# same path and the absolute link target resolves. Prints nothing for a real dir.
set -u
tree="${1:-.}"
[ -L "$tree/build" ] || exit 0
real="$(realpath "$tree/build" 2>/dev/null)" || exit 0
[ -d "$real" ] && [ "$real" != "/" ] && printf '%s\n' "$real"
exit 0
