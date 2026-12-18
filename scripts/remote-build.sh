#!/usr/bin/env bash
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build on a remote host without pushing the source tree across your link.
#
# WHY THIS EXISTS
#   `make remote-sync` rsyncs the working tree. rsync is delta-based, but it
#   still exchanges metadata for every file under lib/ and assets/ before it can
#   decide nothing changed, and a fresh destination directory transfers the whole
#   ~260 MB. On a high-latency link (a hotel, a phone tether) that dominates the
#   build.
#
#   The build host has its own internet. So it fetches the committed history from
#   GitHub itself, at its own speed, and the only thing that crosses YOUR link is
#   a patch of what is not pushed yet — usually a few KB.
#
# WHAT CROSSES YOUR LINK
#   1. `git diff <newest-commit-origin-has>` — every local commit AND every
#      uncommitted edit, as one patch.
#   2. A tar of untracked files (new tests, new sources).
#   Nothing else. Submodules, assets and history come from GitHub to the remote.
#
# USAGE
#   scripts/remote-build.sh [make targets...]        # default: test
#   REMOTE_HOST=buildbox scripts/remote-build.sh -j32 test
#   scripts/remote-build.sh --run '[cfs][homing]'    # build, then run one tag
#
# REMOTE_HOST comes from the build-hosts file (scripts/lib/build_hosts.sh), the
# environment or --host; there is no default. The clone lives in
# REMOTE_BUILD_DIR (default ~/helix-remote on the remote), never REMOTE_DIR:
# that one is mk/remote.mk's rsync target, often a real checkout, and this
# script hard-resets whatever directory it is given.
#
set -euo pipefail

# shellcheck source-path=SCRIPTDIR source=lib/build_hosts.sh
. "$(dirname "${BASH_SOURCE[0]}")/lib/build_hosts.sh"
REMOTE_HOST="${REMOTE_HOST:-}"
REMOTE_DIR="${REMOTE_BUILD_DIR:-\$HOME/helix-remote}"
JOBS="${JOBS:-}"
RUN_TAG=""
QUIET="${QUIET:-0}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --run) RUN_TAG="$2"; shift 2 ;;
        --quiet|-q) QUIET=1; shift ;;
        --host) REMOTE_HOST="$2"; shift 2 ;;
        --dir) REMOTE_DIR="$2"; shift 2 ;;
        *) break ;;
    esac
done
require_build_host REMOTE_HOST || exit 2
MAKE_ARGS=("$@")
[[ ${#MAKE_ARGS[@]} -eq 0 ]] && MAKE_ARGS=(test)

# One TCP+SSH handshake for the whole run, reused by every ssh/scp below. On a
# high-latency link the handshakes cost more than the payload does.
# One master per run: cleanup_ctl ends this run's master, and a shared socket would
# drop every other run multiplexed on it. Under /tmp rather than TMPDIR: macOS's TMPDIR
# alone uses half of the 104-byte socket path limit.
CTL="/tmp/helix-rb-$$-%h-%p"
SSH_OPTS=(-o ConnectTimeout=10 -o ControlMaster=auto -o "ControlPath=$CTL" -o ControlPersist=60s -o Compression=yes)
ssh_() { ssh "${SSH_OPTS[@]}" "$@"; }
cleanup_ctl() { ssh "${SSH_OPTS[@]}" -O exit "$REMOTE_HOST" 2>/dev/null || true; }

say() { printf '\033[36m→\033[0m %s\n' "$*"; }
die() { printf '\033[31m✗\033[0m %s\n' "$*" >&2; exit 1; }

git rev-parse --git-dir >/dev/null 2>&1 || die "not a git repository"
ORIGIN_URL=$(git remote get-url origin) || die "no origin remote"

# The newest commit origin already has. Everything after it — committed or not —
# travels as a patch. `git rev-list HEAD --not --remotes=origin` lists local-only
# commits newest-first, so the oldest one's parent is what the remote can fetch.
# A checkout one commit deep, as a CI run of a pull request holds it, has no
# parent to name: that commit is the base then, and the remote says whether
# origin has it.
OLDEST_LOCAL=$(git rev-list HEAD --not --remotes=origin | tail -1)
BASE=""
if [[ -n "$OLDEST_LOCAL" ]]; then
    BASE=$(git rev-parse --verify --quiet "${OLDEST_LOCAL}^") || BASE=""
fi
[[ -n "$BASE" ]] || BASE=$(git rev-parse HEAD)
say "base (fetched from GitHub by $REMOTE_HOST): $(git rev-parse --short "$BASE")"

# Submodule pins travel as text, not content: the remote checks them out itself.
SUBMODULE_PINS=$(git ls-tree HEAD lib/ | awk '$2 == "commit" { print $4" "$3 }')

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"; cleanup_ctl' EXIT

# Tracked delta. Submodule gitlinks are excluded — `git apply` cannot act on them
# and the pins are handled separately above.
git diff --binary "$BASE" -- . ':(exclude)lib' \
    > "$WORK/local.patch" || true
PATCH_BYTES=$(wc -c < "$WORK/local.patch" | tr -d ' ')

# Untracked files the patch cannot carry (a brand-new test or source file).
git ls-files --others --exclude-standard \
    -- . ':(exclude)build' > "$WORK/untracked.txt"
UNTRACKED_COUNT=$(wc -l < "$WORK/untracked.txt" | tr -d ' ')
if [[ "$UNTRACKED_COUNT" -gt 0 ]]; then
    tar czf "$WORK/untracked.tgz" -T "$WORK/untracked.txt"
else
    : > "$WORK/untracked.tgz"
fi
TAR_BYTES=$(wc -c < "$WORK/untracked.tgz" | tr -d ' ')

say "sending $((PATCH_BYTES / 1024)) KB patch + $((TAR_BYTES / 1024)) KB of $UNTRACKED_COUNT untracked file(s)"

# The clone is resolved on the remote, where ~ means the remote user's home.
# It is hard-reset and cleaned every run, so the script only ever touches a
# directory it created itself, which carries MARKER; anything else is refused.
MARKER=.helix-remote-build
# shellcheck disable=SC2016  # expanded on the remote
REMOTE_DIR_RESOLVE='DIR="'"$REMOTE_DIR"'"; case "$DIR" in "~") DIR=$HOME ;; "~/"*) DIR="$HOME/${DIR#\~/}" ;; esac'

# One-time clone happens ON the remote, from GitHub — not over your link.
ssh_ "$REMOTE_HOST" bash -se <<REMOTE_SETUP
set -euo pipefail
$REMOTE_DIR_RESOLVE
if [ -e "\$DIR" ] && [ ! -e "\$DIR/$MARKER" ]; then
    echo "✗ \$DIR exists but is not a clone this script made (no $MARKER): point --dir or REMOTE_BUILD_DIR at a scratch directory, or touch \$DIR/$MARKER if it is one" >&2
    exit 1
fi
if [ ! -e "\$DIR" ]; then
    echo "→ first run: cloning on \$(hostname) from GitHub (not over your link)"
    git clone --recurse-submodules "$ORIGIN_URL" "\$DIR"
    touch "\$DIR/$MARKER"
fi
REMOTE_SETUP

# The payload goes over scp, NOT piped into ssh: the build script below is
# itself delivered on stdin via heredoc, and one stdin cannot carry both.
PAYLOAD_REMOTE="/tmp/helix-remote-build-$$.tar"
tar czf "$WORK/payload.tar" -C "$WORK" local.patch untracked.tgz
scp -q "${SSH_OPTS[@]}" "$WORK/payload.tar" "$REMOTE_HOST:$PAYLOAD_REMOTE"

ssh_ "$REMOTE_HOST" bash -se <<REMOTE_BUILD
set -euo pipefail
$REMOTE_DIR_RESOLVE
cd "\$DIR"

TMP=\$(mktemp -d); trap 'rm -rf "\$TMP" "$PAYLOAD_REMOTE"' EXIT
tar xzf "$PAYLOAD_REMOTE" -C "\$TMP"

git fetch --quiet origin
git rev-parse --verify --quiet $BASE >/dev/null || {
    echo "✗ $BASE not on origin yet — commit and push, or it cannot be fetched" >&2
    exit 1
}
# reset --hard, not checkout: the previous run left its patch applied as tracked
# modifications, and checkout refuses to discard those. This is a scratch clone
# whose only content is what this script puts there.
git reset --quiet --hard $BASE
git clean -qfd -e build -e .ccache -e $MARKER || true

# A submodule added after this clone was made is registered but never checked
# out. Initialize only those ('-' in status): an initialized one carries the
# previous run's patches, and updating it here would fight reapply-patches.
git submodule status | awk '/^-/ {print \$2}' | while read -r sub; do
    git submodule update --init --quiet -- "\$sub"
done

while read -r path sha; do
    [ -n "\$path" ] || continue
    git -C "\$path" fetch --quiet origin 2>/dev/null || true
    git -C "\$path" checkout --quiet "\$sha" 2>/dev/null || echo "⚠ \$path: no \$sha"
done <<'PINS'
$SUBMODULE_PINS
PINS

if [ -s "\$TMP/local.patch" ]; then
    git apply --whitespace=nowarn "\$TMP/local.patch" || {
        echo "✗ patch did not apply — the remote base may be stale" >&2; exit 1; }
fi
if [ -s "\$TMP/untracked.tgz" ]; then
    tar xzf "\$TMP/untracked.tgz" -C "\$DIR"
fi

# libhv's configure output is host-specific, is never regenerated once
# libhv.a exists, and is written by the build itself — so a TU can include it
# mid-write and die on "unterminated #ifndef". Settle it BEFORE make, and treat
# a file without its closing #endif as absent rather than trusting existence.
if ! tail -1 lib/libhv/hconfig.h 2>/dev/null | grep -q '#endif'; then
    (cd lib/libhv && ./configure --with-http-client >/dev/null 2>&1) \
        || echo "⚠ libhv configure failed"
fi

# No -j unless JOBS names one: the remote's own make then picks it through
# helix-claim jobs, which reads its jobpool, else its cores bounded by the memory
# it may use, a container's limit included. A bare core count would ignore that
# memory.
JOBS_ARG="${JOBS:-}"

# patches/ is per-branch. Moving this clone between branches leaves the
# submodules carrying the previous branch's hunks, and the apply guard reads the
# old marker as "already applied", so the drift gate fails the build. Reconcile
# before compiling; it is a no-op when the patch set has not moved. Safe here
# because this clone owns its submodules outright.
if ! make -q build/.patches-applied >/dev/null 2>&1; then
    make reapply-patches >/tmp/helix-remote-patches.log 2>&1 \
        || { echo "✗ reapply-patches failed"; tail -20 /tmp/helix-remote-patches.log; exit 1; }
fi

echo "→ building on \$(hostname): make \$JOBS_ARG ${MAKE_ARGS[*]}"
if [ "$QUIET" = "1" ]; then
    # A full build prints thousands of [CXX] lines. On a slow link that output
    # costs more than the patch did, and none of it is read unless it fails.
    make \$JOBS_ARG ${MAKE_ARGS[*]} > /tmp/helix-remote-build.log 2>&1
    RC=\$?
    [ \$RC -eq 0 ] || { echo "--- last 40 lines ---"; tail -40 /tmp/helix-remote-build.log; }
    [ \$RC -eq 0 ] && grep -cE '^\[(CXX|CC)\]' /tmp/helix-remote-build.log \
        | sed 's/^/compiled: /' || true
else
    make \$JOBS_ARG ${MAKE_ARGS[*]}
    RC=\$?
fi
echo "BUILD_RC=\$RC"
[ \$RC -eq 0 ] || exit \$RC

if [ -n "$RUN_TAG" ]; then
    echo "→ ./build/bin/helix-tests '$RUN_TAG'"
    ./build/bin/helix-tests "$RUN_TAG"
fi
REMOTE_BUILD
