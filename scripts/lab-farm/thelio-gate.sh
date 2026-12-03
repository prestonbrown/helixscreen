#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The forced command of the lab farm's nightly key in thelio's authorized_keys (#1910). The
# nightly run on helix-dev has no claim registry and no gh of its own; this gate gives it
# exactly two things on thelio, and nothing else:
#
#   claim take device:<name> <op> [--note <words...>]   a device claim, pid-less and tagged
#                                                        [helix-dev nightly]; --pid is dropped
#   claim release device:<name>                          only a claim carrying that tag
#   claim check device:<name>                            FREE | LIVE | STALE
#   report-1910                                          the body on stdin (at most
#                                                        HELIX_GATE_MAX_BODY bytes, 16384) as
#                                                        one comment on #1910
#
# The command arrives in SSH_ORIGINAL_COMMAND and is split into words on spaces here; no word
# ever reaches a shell. A device name is [a-z0-9_-]+ and an op [a-z0-9_-]+; a note word is
# printable and free of quotes, backslashes, backticks and $. A report is refused when it
# holds an IPv4 address, a bracketed IPv6 one or a user@host. Anything else exits 126, and
# every call, allowed or refused, is logged with a timestamp to HELIX_GATE_LOG (default
# ${XDG_STATE_HOME:-~/.local/state}/helix-lab-farm/gate.log).
#
# authorized_keys on thelio (one line; the key is helix-dev's ~/.ssh/helix-lab-gate.pub):
#   command="<main checkout>/scripts/lab-farm/thelio-gate.sh",no-pty,no-port-forwarding,no-agent-forwarding,no-X11-forwarding ssh-ed25519 AAAA... helix-dev-lab-farm
# The main checkout's copy, not a worktree's: helix-claim keeps its claims in that repository.
#
# Test hooks: HELIX_GATE_CLAIM (the helix-claim to run; default the checkout's own) and
# HELIX_GATE_GH (the gh to run).

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CLAIM="${HELIX_GATE_CLAIM:-$HERE/../helix-claim}"
GH="${HELIX_GATE_GH:-gh}"
LOG="${HELIX_GATE_LOG:-${XDG_STATE_HOME:-$HOME/.local/state}/helix-lab-farm/gate.log}"
MAX_BODY="${HELIX_GATE_MAX_BODY:-16384}"
TAG="[helix-dev nightly]"
REPO_SLUG=prestonbrown/helixscreen

gate_log() {
    mkdir -p "$(dirname "$LOG")" 2>/dev/null
    printf '%s %s\n' "$(date '+%Y-%m-%dT%H:%M:%S%z')" "$*" >>"$LOG" 2>/dev/null
}

refuse() {
    gate_log "REFUSED ($1): ${SSH_ORIGINAL_COMMAND:-}"
    echo "thelio-gate: refused: $1" >&2
    exit 126
}

# A report body names no LAN address and no account: 0 when it is clean.
gate_body_clean() {
    ! grep -Eq '(^|[^0-9])[0-9]{1,3}(\.[0-9]{1,3}){3}([^0-9]|$)|\[[0-9A-Fa-f:]*:[0-9A-Fa-f:]*\]|[A-Za-z0-9._-]+@[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)*' <<<"$1"
}

cmd="${SSH_ORIGINAL_COMMAND:-}"
case "$cmd" in
    *$'\n'* | *$'\r'* | *$'\t'*) refuse "control character" ;;
esac
read -r -a w <<<"$cmd"

case "${w[0]:-}" in
claim)
    verb="${w[1]:-}" res="${w[2]:-}"
    [[ "$res" =~ ^device:[a-z0-9_-]+$ ]] || refuse "resource must be device:<name>"
    case "$verb" in
    take)
        op="${w[3]:-}"
        [[ "$op" =~ ^[a-z0-9_-]+$ ]] || refuse "op must be [a-z0-9_-]+"
        note=() i=4
        while [ "$i" -lt "${#w[@]}" ]; do
            case "${w[$i]}" in
                --note) i=$((i + 1))
                        while [ "$i" -lt "${#w[@]}" ] && [ "${w[$i]}" != --pid ]; do
                            note+=("${w[$i]}"); i=$((i + 1))
                        done ;;
                --pid) [[ "${w[$((i + 1))]:-}" =~ ^[0-9]+$ ]] || refuse "--pid takes a number"
                       i=$((i + 2)) ;;
                *) refuse "unknown take argument" ;;
            esac
        done
        for word in "${note[@]+"${note[@]}"}"; do
            [[ "$word" =~ ^[[:print:]]+$ && ! "$word" =~ [\"\'\`\$\\] ]] || refuse "note word"
        done
        gate_log "ALLOWED claim take $res $op"
        exec "$CLAIM" take "$res" "$op" --note "${note[*]+"${note[*]}"} $TAG"
        ;;
    release)
        [ "${#w[@]}" -eq 3 ] || refuse "release takes only the resource"
        out=$("$CLAIM" check "$res" 2>&1)
        case "$out" in
            FREE*|*"note="*"$TAG"*) ;;
            *) refuse "release of a claim the nightly does not hold" ;;
        esac
        gate_log "ALLOWED claim release $res"
        exec "$CLAIM" release "$res"
        ;;
    check)
        [ "${#w[@]}" -eq 3 ] || refuse "check takes only the resource"
        gate_log "ALLOWED claim check $res"
        exec "$CLAIM" check "$res"
        ;;
    *) refuse "claim verb must be take, release or check" ;;
    esac
    ;;
report-1910)
    [ "${#w[@]}" -eq 1 ] || refuse "report-1910 takes no arguments"
    body=$(head -c $((MAX_BODY + 1)) | tr -d '\000')
    [ -n "$body" ] || refuse "empty report"
    [ "${#body}" -le "$MAX_BODY" ] || refuse "report over $MAX_BODY bytes"
    gate_body_clean "$body" || refuse "report names an address or an account"
    gate_log "ALLOWED report-1910 (${#body} bytes)"
    printf '%s\n' "$body" | "$GH" issue comment 1910 --repo "$REPO_SLUG" --body-file -
    ;;
*) refuse "not an allowed command" ;;
esac
