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
# Anything else exits 2. The ssh call and its settings (LAB_NIGHTLY_GATE and the rest, from
# the nightly's env file) are gate-ssh.sh's.

set -uo pipefail

. "$(dirname "${BASH_SOURCE[0]}")/gate-ssh.sh"
[ -n "${LAB_NIGHTLY_GATE:-}" ] || { echo "claim-via-gate: LAB_NIGHTLY_GATE is not set" >&2; exit 2; }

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
    lab_gate_ssh claim take "$res" "$op" ${note:+--note $note}
    ;;
release-if-owned-by)
    lab_gate_ssh claim release "${3:-}"
    ;;
*)
    echo "claim-via-gate: only take and release-if-owned-by" >&2
    exit 2
    ;;
esac
