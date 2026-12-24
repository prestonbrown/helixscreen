#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Diagnostic-upload gate wiring (prestonbrown/helixscreen#1410).

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
}

@test "official packaging builds default to uploads on, everything else off" {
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
