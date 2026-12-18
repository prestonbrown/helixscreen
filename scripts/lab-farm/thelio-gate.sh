#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The forced command of the lab farm's nightly key in thelio's authorized_keys (#1910). The
# nightly run on helix-dev has no claim registry and no gh of its own; this gate gives it
# exactly two things on thelio, and nothing else:
#
#   claim take device:<name> <op> [--note <words...>]   a device claim owned by no process
#                                                        (helix-claim --no-pid) and tagged
#                                                        [helix-dev nightly]; --pid is dropped
#   claim release device:<name>                          only a claim carrying that tag
#   claim check device:<name>                            FREE | LIVE | STALE
#   report-1910                                          the body on stdin (at most
#                                                        HELIX_GATE_MAX_BODY bytes, 16384) as
#                                                        one comment on #1910
#
# It runs only as installed by install-thelio-gate.sh, outside any working tree: beside it
# sit helix-claim, gate.conf (the claim store, gh, the commit) and SHA256SUMS, and it refuses
# to run when any of them does not match its sum. The claim store is pinned there, never
# found from the working directory (a forced command starts in $HOME).
#
# The command arrives in SSH_ORIGINAL_COMMAND and is split into words on spaces here; no word
# ever reaches a shell. A device name is [a-z0-9_-]+ and an op [a-z0-9_-]+; a note word is
# printable and free of quotes, backslashes, backticks and $. A report is refused when it
# holds an @, an IPv4 address, an IPv6 shape, a .local name or a credential shape (a GitHub
# token prefix, a hex run of 32 or more, a run of 40 or more base64 letters, digits, + or =;
# a / breaks the run, so a path is not one). Anything else exits
# 126, and every call, allowed or refused, is logged with a timestamp to HELIX_GATE_LOG
# (default ${XDG_STATE_HOME:-~/.local/state}/helix-lab-farm/gate.log; the command cut to 200
# characters, control bytes replaced; the newest 32 KB kept once it passes 64 KB).
#
# authorized_keys on thelio (one line; install-thelio-gate.sh prints it with the paths and
# the helix-dev address filled in):
#   restrict,command="<install dir>/thelio-gate.sh",from="<helix-dev address>" ssh-ed25519 AAAA... helix-dev-lab-farm

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LOG="${HELIX_GATE_LOG:-${XDG_STATE_HOME:-$HOME/.local/state}/helix-lab-farm/gate.log}"
MAX_BODY="${HELIX_GATE_MAX_BODY:-16384}"
TAG="[helix-dev nightly]"
REPO_SLUG=prestonbrown/helixscreen

gate_log() {
    local line
    mkdir -p "$(dirname "$LOG")" 2>/dev/null
    line=$(printf '%s' "$*" | tr -c '[:print:]' '?' | cut -c1-200)
    printf '%s %s\n' "$(date '+%Y-%m-%dT%H:%M:%S%z')" "$line" >>"$LOG" 2>/dev/null
    if [ "$(wc -c <"$LOG" 2>/dev/null || echo 0)" -gt 65536 ]; then
        tail -c 32768 "$LOG" >"$LOG.n" 2>/dev/null && mv -f "$LOG.n" "$LOG"
    fi
}

refuse() {
    gate_log "REFUSED ($1): ${SSH_ORIGINAL_COMMAND:-}"
    echo "thelio-gate: refused: $1" >&2
    exit 126
}

# A report body fit for a public comment: 0 when it names no account, address, local host
# or credential.
gate_body_clean() {
    case "$1" in *@*) return 1 ;; esac
    ! grep -Eq '(^|[^0-9])[0-9]{1,3}(\.[0-9]{1,3}){3}([^0-9]|$)|::|[0-9A-Fa-f]*[A-Fa-f][0-9A-Fa-f]*(:[0-9A-Fa-f]*){2,}|[0-9A-Fa-f]+(:[0-9A-Fa-f]*){4,}|\.local\b|gh[pousr]_|github_pat_|[0-9A-Fa-f]{32}|[A-Za-z0-9+=]{40}' <<<"$1"
}

# The installed files are the ones the installer summed.
( cd "$HERE" && [ -f SHA256SUMS ] && sha256sum --quiet --strict -c SHA256SUMS ) >/dev/null 2>&1 ||
    refuse "installed files do not match SHA256SUMS (reinstall with install-thelio-gate.sh)"
CLAIM_DIR="" GH=""
while IFS='=' read -r k v; do
    case "$k" in
        HELIX_GATE_CLAIM_DIR) CLAIM_DIR=$v ;;
        HELIX_GATE_GH) GH=$v ;;
    esac
done <"$HERE/gate.conf"
[ -n "$CLAIM_DIR" ] && [ -n "$GH" ] || refuse "gate.conf names no claim store or gh"
CLAIM="$HERE/helix-claim"

cmd="${SSH_ORIGINAL_COMMAND:-}"
case "$cmd" in
    *[[:cntrl:]]*) refuse "control character" ;;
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
        HELIX_CLAIM_DIR="$CLAIM_DIR" exec "$CLAIM" take "$res" "$op" --no-pid \
            --note "${note[*]+"${note[*]}"} $TAG"
        ;;
    release)
        [ "${#w[@]}" -eq 3 ] || refuse "release takes only the resource"
        # The claim's own record: check prints a note only up to its first comma. A pid-owned
        # claim helix-claim itself refuses to release while its owner lives.
        f="$CLAIM_DIR/device_${res#device:}.json"
        if [ -f "$f" ] && ! grep -qF "$TAG\"" "$f"; then
            refuse "release of a claim the nightly does not hold"
        fi
        gate_log "ALLOWED claim release $res"
        # The tag says the nightly took it, which is all --force overrides for a claim no
        # process owns.
        HELIX_CLAIM_DIR="$CLAIM_DIR" exec "$CLAIM" release "$res" --force
        ;;
    check)
        [ "${#w[@]}" -eq 3 ] || refuse "check takes only the resource"
        gate_log "ALLOWED claim check $res"
        HELIX_CLAIM_DIR="$CLAIM_DIR" exec "$CLAIM" check "$res"
        ;;
    *) refuse "claim verb must be take, release or check" ;;
    esac
    ;;
report-1910)
    [ "${#w[@]}" -eq 1 ] || refuse "report-1910 takes no arguments"
    tmp=$(mktemp) || refuse "no temp file"
    trap 'rm -f "$tmp"' EXIT
    head -c $((MAX_BODY + 1)) | tr -d '\000' >"$tmp"
    size=$(wc -c <"$tmp")
    [ "$size" -gt 0 ] || refuse "empty report"
    [ "$size" -le "$MAX_BODY" ] || refuse "report over $MAX_BODY bytes"
    gate_body_clean "$(cat "$tmp")" || refuse "report names an account, address, local host or credential"
    gate_log "ALLOWED report-1910 ($size bytes)"
    "$GH" issue comment 1910 --repo "$REPO_SLUG" --body-file - <"$tmp"
    ;;
*) refuse "not an allowed command" ;;
esac
