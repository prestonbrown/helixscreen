#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# gen-pq-release-keys.sh main|dev OUT_DIR
#
# Generates one key's post-quantum halves for release signing (docs/devel/RELEASE_SIGNING.md):
# an ML-DSA-87 and an SLH-DSA-SHAKE-128f private key, written to OUT_DIR (created mode 700,
# outside the repository), and their public key lines, written to the .pub file clients
# compile in (.github/release-pq.pub for main, .github/release-pq-dev.pub for dev). It then
# prints the C++ literal for include/system/release_signature.h.
#
# Run it on an offline machine with OpenSSL 3.5 or later. The private keys go into the
# release-signing environment's secrets (HELIX_RELEASE_MLDSA_KEY and HELIX_RELEASE_SLHDSA_KEY,
# or HELIX_DEV_* for dev) and an offline backup, and never into the repository.

set -euo pipefail

usage() { echo "Usage: $0 main|dev OUT_DIR" >&2; exit 2; }
[[ $# -eq 2 ]] || usage
case "$1" in
    main) pub_name=release-pq.pub; prefix=HELIX_RELEASE; constant=kReleasePqKeys ;;
    dev) pub_name=release-pq-dev.pub; prefix=HELIX_DEV; constant=kDevPqKeys ;;
    *) usage ;;
esac
out=$2
repo=$(cd "$(dirname "$0")/.." && pwd)
pub="$repo/.github/$pub_name"

# shellcheck source=lib/pq_sign.sh
source "$repo/scripts/lib/pq_sign.sh"
pq_require_openssl

out_abs=$(mkdir -p "$out" && cd "$out" && pwd)
case "$out_abs/" in
    "$repo"/*) echo "::error::$out is inside the repository; private keys never go there" >&2; exit 1 ;;
esac
chmod 700 "$out_abs"
mldsa="$out_abs/$1-mldsa87.pem"
slhdsa="$out_abs/$1-slhdsa-shake-128f.pem"
for f in "$mldsa" "$slhdsa"; do
    [[ ! -e "$f" ]] || { echo "::error::$f exists; refusing to replace a key" >&2; exit 1; }
done

pq_generate M8 "$mldsa"
pq_generate S1 "$slhdsa"
{
    echo "untrusted comment: helixscreen $1 release post-quantum public keys"
    pq_key_line M8 "$mldsa"; echo
    pq_key_line S1 "$slhdsa"; echo
} > "$pub"

# Prove the pair before anyone commits it: a signature by each key verifies against the
# lines just written.
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
echo '{}' > "$work/probe.json"
pq_sign "$work/probe.json" probe "$mldsa" "$slhdsa" "$work/probe.json.pqsig"
pq_keys_hold "$pub" "$mldsa" "$slhdsa"

cat <<EOF
Private keys (secrets ${prefix}_MLDSA_KEY and ${prefix}_SLHDSA_KEY, plus an offline backup):
  $mldsa
  $slhdsa
Public keys written to .github/$pub_name. Set $constant in include/system/release_signature.h to:

inline constexpr std::string_view $constant =
EOF
while IFS= read -r line; do printf '    "%s\\n"\n' "$line"; done < "$pub"
echo "    ;"
