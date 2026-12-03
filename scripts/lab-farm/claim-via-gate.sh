#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# HELIX_CLAIM for a lab-farm run on helix-dev (#1910): the device claims live in the main
# checkout on thelio, reached through thelio-gate.sh. It takes the two calls lab-farm.sh
# makes and nothing else:
#
#   take device:<name> <op> [--note <text>] [--pid <n>]   claim take on thelio (pid-less there:
#                                                          this machine's pids mean nothing to it)
#   release-if-owned-by <pid> device:<name>                claim release on thelio, which lets go
#                                                          only of a claim the nightly took
#
# Anything else exits 2. LAB_NIGHTLY_GATE names the gate's ssh destination and
# LAB_NIGHTLY_GATE_KEY its key (default ~/.ssh/helix-lab-gate); both come from the
# nightly's env file.

set -uo pipefail

GATE="${LAB_NIGHTLY_GATE:-}"
KEY="${LAB_NIGHTLY_GATE_KEY:-$HOME/.ssh/helix-lab-gate}"
[ -n "$GATE" ] || { echo "claim-via-gate: LAB_NIGHTLY_GATE is not set" >&2; exit 2; }

gate() {
    ssh -i "$KEY" -o BatchMode=yes -o ConnectTimeout=15 -o IdentitiesOnly=yes "$GATE" "$@"
}

case "${1:-}" in
take)
    res="${2:-}" op="${3:-}" note=""
    shift 3 2>/dev/null || { echo "claim-via-gate: take needs a resource and an op" >&2; exit 2; }
    while [ $# -gt 0 ]; do
        case "$1" in
            --note) note="${2:-}"; shift 2 ;;
            --pid) shift 2 ;;
            *) echo "claim-via-gate: unknown take argument $1" >&2; exit 2 ;;
        esac
    done
    # The gate splits on spaces and refuses quotes, so the note travels as plain words.
    note=$(printf '%s' "$note" | tr -c '[:alnum:] .,:;/@_=+()-' ' ')
    # shellcheck disable=SC2086  # the note goes as words
    gate claim take "$res" "$op" ${note:+--note $note}
    ;;
release-if-owned-by)
    gate claim release "${3:-}"
    ;;
*)
    echo "claim-via-gate: only take and release-if-owned-by" >&2
    exit 2
    ;;
esac
