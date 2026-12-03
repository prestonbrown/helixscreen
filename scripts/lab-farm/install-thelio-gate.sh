#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Installs the lab farm's thelio gate (#1910) outside any working tree, so the forced command
# never runs code someone is editing:
#
#   install-thelio-gate.sh <helix-dev address> [--commit REF] [--dest DIR] [--gh PATH]
#
# From the main checkout this script lives in, it copies scripts/lab-farm/thelio-gate.sh and
# scripts/helix-claim as of REF (default origin/main, fetched first: the checkout's own HEAD
# may be anyone's branch) into DIR (default ~/.local/libexec/helix-lab-gate; no spaces, since
# sshd runs command= through a shell), writes gate.conf (the main checkout's claim store, the
# gh to run, the commit) and SHA256SUMS of all three, makes them read-only (files 0500/0400,
# the directory 0500), and prints the authorized_keys line for helix-dev's key, restricted to
# <helix-dev address>. gh is kept as given (default the one on PATH), never resolved through
# a link: a snap gh must be run by its own name. Run it again to install another commit. The
# gate refuses to run when a file no longer matches its sum.

set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
addr="" ref="" dest="${XDG_DATA_HOME:-$HOME/.local}/libexec/helix-lab-gate" gh=""
while [ $# -gt 0 ]; do
    case "$1" in
        --commit) ref="${2:?--commit needs a ref}"; shift 2 ;;
        --dest) dest="${2:?--dest needs a directory}"; shift 2 ;;
        --gh) gh="${2:?--gh needs a path}"; shift 2 ;;
        -h|--help) sed -n '7,8p' "${BASH_SOURCE[0]}" | sed 's/^# //'; exit 0 ;;
        -*) echo "install-thelio-gate: unknown option $1" >&2; exit 2 ;;
        *) [ -z "$addr" ] || { echo "install-thelio-gate: one address" >&2; exit 2; }; addr=$1; shift ;;
    esac
done
[ -n "$addr" ] || { sed -n '7,8p' "${BASH_SOURCE[0]}" | sed 's/^# //' >&2; exit 2; }
[[ "$addr" =~ ^[0-9A-Za-z.:/,*-]+$ ]] || { echo "install-thelio-gate: '$addr' is no address pattern" >&2; exit 2; }
[ -n "$gh" ] || gh=$(command -v gh) || { echo "install-thelio-gate: no gh on PATH; pass --gh" >&2; exit 2; }
[ -x "$gh" ] || { echo "install-thelio-gate: $gh is not executable" >&2; exit 2; }
case "$gh" in /*) ;; *) gh="$(cd "$(dirname "$gh")" && pwd)/$(basename "$gh")" ;; esac
"$gh" --version >/dev/null 2>&1 || { echo "install-thelio-gate: $gh --version failed" >&2; exit 2; }
dest=$(realpath -m "$dest")
[[ "$dest" =~ ^[A-Za-z0-9._/-]+$ ]] || { echo "install-thelio-gate: '$dest' holds a character sshd's command= would split on" >&2; exit 2; }
if [ -z "$ref" ]; then
    git -C "$HERE" fetch -q origin main ||
        { echo "install-thelio-gate: fetching origin/main failed; pass --commit" >&2; exit 2; }
    ref=origin/main
fi

common=$(git -C "$HERE" rev-parse --path-format=absolute --git-common-dir)
claims="$(dirname "$common")/.helix-claims"
sha=$(git -C "$HERE" rev-parse --verify "$ref^{commit}")

[ -d "$dest" ] && chmod u+w "$dest" "$dest"/* 2>/dev/null || true
mkdir -p "$dest"
git -C "$HERE" show "$sha:scripts/lab-farm/thelio-gate.sh" >"$dest/thelio-gate.sh"
git -C "$HERE" show "$sha:scripts/helix-claim" >"$dest/helix-claim"
printf 'HELIX_GATE_CLAIM_DIR=%s\nHELIX_GATE_GH=%s\nHELIX_GATE_COMMIT=%s\n' "$claims" "$gh" "$sha" >"$dest/gate.conf"
( cd "$dest" && sha256sum thelio-gate.sh helix-claim gate.conf >SHA256SUMS )
chmod 0500 "$dest/thelio-gate.sh" "$dest/helix-claim"
chmod 0400 "$dest/gate.conf" "$dest/SHA256SUMS"
chmod 0500 "$dest"

echo "installed thelio-gate at $sha in $dest; claims in $claims"
echo "authorized_keys line (append helix-dev's ~/.ssh/helix-lab-gate.pub):"
printf 'restrict,command="%s/thelio-gate.sh",from="%s" ' "$dest" "$addr"
echo
