#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build provenance and deploy wiring.
#
# Both rules here exist because their failure mode is SILENT — the build
# succeeds and the deploy reports success, and you only find out when the
# evidence you collected on a printer turns out to be unattributable, or when
# `helix-screen ctl` cannot reach a device you deliberately built ctl into.

load helpers

# The git-hash cases need git to answer, as it does in a checkout, and
# scratch_tree has no .git: it gets a repository of its own with one commit.
setup_file() {
    (cd "$(scratch_tree)" &&
        env -u GIT_DIR -u GIT_WORK_TREE -u GIT_INDEX_FILE sh -c '
            git init -q &&
            git -c user.name=bats -c user.email=bats@invalid -c core.hooksPath=/dev/null \
                -c commit.gpgsign=false commit -q --allow-empty -m scratch')
}

setup() {
    cd "$(scratch_tree)" || return 1
    # The docker targets' recipes probe for their toolchain image on lines that
    # also name $(MAKE), which a dry run executes.
    mock_command_script docker 'exit 0'
}

# --- HELIX_GIT_HASH override -----------------------------------------------
# A cross build compiles inside a container that bind-mounts the source tree
# only. A git WORKTREE's .git is a file pointing at $MAIN/.git/worktrees/<name>,
# a path outside that mount, so git cannot resolve HEAD in there. mk/cross.mk
# resolves it on the host and passes it in; this is the receiving end.

@test "gen-git-hash takes HELIX_GIT_HASH over git, and reports unknown with neither" {
    local nogit="$BATS_TEST_TMPDIR/nogit" row dir override want n=0
    mkdir -p "$nogit"
    cp scripts/gen-git-hash.sh "$nogit/"
    [ -n "$(git rev-parse --short HEAD)" ]
    # The ceiling keeps git's upward walk from finding a checkout above the temp dir.
    for row in "$nogit|deadbee1|deadbee1" "$nogit||unknown" "$PWD/scripts|cafe1234|cafe1234"; do
        IFS='|' read -r dir override want <<<"$row"
        n=$((n + 1))
        run env -u GIT_DIR HELIX_GIT_HASH="$override" GIT_CEILING_DIRECTORIES="$BATS_TEST_TMPDIR" \
            BUILD_DIR="$BATS_TEST_TMPDIR/b$n" sh -c "cd '${dir%/scripts}' && '$dir/gen-git-hash.sh'"
        [ "$status" -eq 0 ] &&
            grep -qF "#define HELIX_GIT_HASH \"$want\"" "$BATS_TEST_TMPDIR/b$n/generated/helix_git_hash.h" ||
            { echo "row: $row: $output"; return 1; }
    done
}

# --- every source-mounting container gets the host context ------------------

# A container bind-mounts the source only: a worktree's .git points outside it, and
# the remote build host gets no .git at all, so the host passes the hash in.
# $(PWD) is the invoking shell's directory, so `make -C <worktree>` would build
# that shell's tree. Without --init, make is the container's PID 1.
@test "docker and remote builds compile this tree and carry its git hash" {
    local line ctx bad
    bad=$(grep -n 'docker run' mk/cross.mk | grep -F '"$(CURDIR)":/src' | grep -v DOCKER_HOST_CONTEXT || true)
    bad+=$(grep -n 'docker run' mk/cross.mk | grep -F '$(PWD)' || true)
    bad+=$(grep -n 'ssh $(REMOTE_SSH_TARGET) "cd $(REMOTE_DIR) && ' mk/remote.mk |
        grep -F 'make ' | grep -v 'make clean' | grep -v REMOTE_MAKE_ENV || true)
    [ -z "$bad" ] || { echo "these build the wrong tree or lose the hash: $bad"; return 1; }
    ctx=$(grep -E '^DOCKER_HOST_CONTEXT *=' mk/cross.mk)
    for line in DOCKER_WORKTREE_MOUNT DOCKER_GIT_HASH_ENV --init; do
        contains "$line" "$ctx"
    done
    run make -n k1-docker
    contains "-e HELIX_GIT_HASH=$(git rev-parse --short HEAD)" "$output"
    run make -n k1-docker HELIX_GIT_HASH=feedface
    contains "-e HELIX_GIT_HASH=feedface" "$output"
}

# --- build features stamp ---------------------------------------------------

# A dual-link build's second binary lives in a directory the main link rule never
# touches, and deploy and release targets read the stamp from the directory they handle.
@test "both link rules record remote control in the build-features stamp" {
    local f
    for f in mk/rules.mk mk/pi-dual-link.mk; do
        grep -F build-features "$f" | grep -q remote_control || { echo "row: $f"; return 1; }
    done
}

# --- developer vs production remote control ---------------------------------
# Every developer build carries the helixctl server; only the production
# packaging path drops it. Both halves fail SILENTLY if they regress — a dev
# rig you cannot drive reads as "ctl is broken", and a release that ships the
# server exposes a socket that can drive the whole UI on a customer's printer.

@test "package-% marks packaging for every platform, shared docker targets included" {
    # package-mips, package-k1 and package-ad5x all drive mips-docker. A
    # per-target variable written on the docker rule instead of the package rule
    # would give one of them the developer default.
    for t in package-ad5m package-cc1 package-pi package-pi32 package-mips \
             package-k1 package-ad5x package-k2 \
             package-snapmaker-u1 package-x86; do
        run make -n "$t"
        # See the note above on why status is not asserted here.
        [[ "$output" == *'ENABLE_REMOTE_CONTROL=no'* ]] || {
            echo "$t never forwarded the packaging default"
            return 1
        }
        [[ "$output" != *'ENABLE_REMOTE_CONTROL=yes'* ]] || {
            echo "$t forwarded ENABLE_REMOTE_CONTROL=yes into a production build"
            return 1
        }
    done
}

@test "CI's release workflow marks its build as packaging" {
    # release.yml builds through a bare `make PLATFORM_TARGET=...` inside its own
    # container and never runs package-*, so the marker has to be explicit there.
    run grep -F 'make PLATFORM_TARGET=' .github/workflows/release.yml
    [ "$status" -eq 0 ]
    [[ "$output" == *'HELIX_PACKAGING=1'* ]]
}

@test "every release target refuses a binary built with the server" {
    # The stamp is what the binary actually contains; HELIX_PACKAGING is only
    # what the caller intended. release-* copies whatever is already in
    # build/<plat>/bin, so it has to check the former.
    run python3 - <<'PY'
import re, sys
text = open("mk/cross.mk").read()
missing = []
for m in re.finditer(r'^(release-[a-z0-9-]+):\s*\|\s*(.+)$', text, re.M):
    target, prereqs = m.group(1), m.group(2)
    body = text[m.end():]
    body = body[:body.index("\n\n")] if "\n\n" in body else body
    dirs = {d.group(1) for d in re.finditer(r'(build/[a-z0-9-]+/bin)/', prereqs)}
    checked = set(re.findall(r'assert-no-remote-control,(build/[a-z0-9-]+/bin)\)', body))
    if dirs - checked:
        missing.append("%s: unchecked %s" % (target, ", ".join(sorted(dirs - checked))))
if missing:
    print("\n".join(missing))
    sys.exit(1)
PY
    [ "$status" -eq 0 ]
}
