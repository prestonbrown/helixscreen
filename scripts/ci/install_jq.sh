#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Puts jq 1.7.1 first on PATH for a CI job that runs the shell suite.
#
#   scripts/ci/install_jq.sh
#
# ubuntu-22.04 ships jq 1.6, which spends about 40 ms starting up on every call;
# 1.7 starts in about 1 ms. The shell tests and the scripts they drive call jq
# thousands of times a run. The download is checked against its release checksum.
set -euo pipefail

version=1.7.1
sha256=5942c9b0934e510ee61eb3e30273f1b3fe2590df93933a93d7c58b81d19c8ff5
dest=/usr/local/bin/jq

tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
curl -fsSL --retry 3 -o "$tmp" "https://github.com/jqlang/jq/releases/download/jq-$version/jq-linux-amd64"
echo "$sha256  $tmp" | sha256sum -c --quiet -
sudo install -m 0755 "$tmp" "$dest"
[ "$(command -v jq)" = "$dest" ] || { echo "install_jq.sh: $dest is not first on PATH ($(command -v jq))" >&2; exit 1; }
jq --version
