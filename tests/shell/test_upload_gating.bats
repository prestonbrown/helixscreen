#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Diagnostic-upload gate wiring (prestonbrown/helixscreen#1410).
#
# The runtime behaviour is covered by tests/unit/test_diag_upload_gate.cpp.
# What can break SILENTLY is the plumbing this file pins: the compile default
# (official packaging builds upload, everything else defaults off), the
# docker-boundary forwarding, the build-features stamp, and the deploy-time
# env stamp that keeps our rigs uploading. Lose any of those and the build is
# green while a whole class of binaries quietly stops reporting — or a fork's
# build quietly keeps hitting our CDN.

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
}

@test "official packaging builds default to uploads on, everything else off" {
    # The yes must sit in the HELIX_PACKAGING branch and the no in its else —
    # the ENABLE_REMOTE_CONTROL block has the same ifeq shape with the
    # polarity flipped, so keying on the variable name alone is not enough.
    run python3 - <<'PY'
import sys
lines = open("Makefile").read().splitlines()
iy = next(i for i, l in enumerate(lines) if "ENABLE_DIAGNOSTIC_UPLOADS ?= yes" in l)
preceding_ifeqs = [l for l in lines[:iy] if l.lstrip().startswith("ifeq")]
assert preceding_ifeqs and "HELIX_PACKAGING),1" in preceding_ifeqs[-1], \
    "yes default not inside the HELIX_PACKAGING branch: %r" % preceding_ifeqs[-1:]
ino = next(i for i, l in enumerate(lines) if "ENABLE_DIAGNOSTIC_UPLOADS ?= no" in l)
assert any(l.strip() == "else" for l in lines[iy:ino]), \
    "no default not in the else branch of the same rule"
PY
    [ "$status" -eq 0 ]
}

@test "every container make invocation forwards the upload default" {
    # HELIX_PACKAGING is a target-specific variable and never crosses the
    # `docker run` boundary, so each inner make must be handed the resolved
    # ENABLE_DIAGNOSTIC_UPLOADS and ENABLE_MOCKS the same way it is handed
    # remote control.
    run python3 - <<'PY'
import sys
bad = [line.rstrip() for line in open("mk/cross.mk")
       if "$(DOCKER_REMOTE_CONTROL)" in line
       and ("$(DOCKER_DIAG_UPLOADS)" not in line or "$(DOCKER_MOCKS)" not in line)
       and line.lstrip().startswith("make ")]
if bad:
    print("docker make lines without the upload or mock default:")
    print("\n".join(bad))
    sys.exit(1)
PY
    [ "$status" -eq 0 ]
}

