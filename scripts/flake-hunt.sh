#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# make flake-hunt: run the flake hunt where the suite runs fast.
#
# A round is the whole fast tier once, so the hunt belongs on the test host
# when one is configured: scripts/test-host-run.sh builds the binary there and
# runs scripts/flake_hunt.py in the synced mirror, uncommitted edits included.
# The verdict and every shard command to run again print here; the reports
# stay under build/flake-hunt/ in that mirror.
#
#   FLAKE_LOCAL=1   run here anyway (the binary has to be built here)
#
# Arguments pass to flake_hunt.py unchanged.
set -u

top=$(git rev-parse --show-toplevel) || exit 2
cd "$top" || exit 2

if [ "${FLAKE_LOCAL:-0}" = 1 ] || [ -z "${HELIX_TEST_HOST:-}" ]; then
    exec python3 scripts/flake_hunt.py "$@"
fi

echo "flake-hunt: running on the test host ($HELIX_TEST_HOST)" >&2
exec scripts/test-host-run.sh exec --build -- python3 scripts/flake_hunt.py "$@"
