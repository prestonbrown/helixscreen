#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The post-quantum half of a release manifest's signatures (docs/devel/RELEASE_SIGNING.md):
# `<manifest>.pqsig`, signed with OpenSSL 3.5 or later. Sourced by sign-release-manifest.sh and
# gen-pq-release-keys.sh.
#
# A key line is base64 of: algorithm (2) | key id (8) | public key, where the key id is the first
# 8 bytes of SHA-512(public key). Algorithms: M8 = ML-DSA-87, S1 = SLH-DSA-SHAKE-128f.
# Both signatures cover SHA-512(manifest) followed by the trusted comment, with the FIPS
# context string below; src/update/release_signature.cpp checks exactly this.

PQ_CONTEXT="helixscreen-release-v1"

# The OpenSSL algorithm name, raw public key length and .pqsig tag of each algorithm.
pq_openssl_alg() { case "$1" in M8) echo ML-DSA-87 ;; S1) echo SLH-DSA-SHAKE-128f ;; esac; }
pq_pub_len() { case "$1" in M8) echo 2592 ;; S1) echo 32 ;; esac; }

# Fails unless openssl knows both algorithms (3.5 or later).
pq_require_openssl() {
    local tag
    for tag in M8 S1; do
        if ! openssl list -signature-algorithms 2>/dev/null | grep -qi -- "$(pq_openssl_alg "$tag")"; then
            echo "::error::openssl $(openssl version 2>/dev/null | awk '{print $2}') has no $(pq_openssl_alg "$tag"); release signing needs OpenSSL 3.5 or later" >&2
            return 1
        fi
    done
}

# pq_key_line TAG PEM: the .pub key line of the private key in PEM.
pq_key_line() {
    local tag=$1 pem=$2 dir
    dir=$(mktemp -d) || return 1
    # The raw key is the tail of the DER SubjectPublicKeyInfo.
    if ! openssl pkey -in "$pem" -pubout -outform DER 2>/dev/null | tail -c "$(pq_pub_len "$tag")" > "$dir/pub" ||
       [[ $(wc -c < "$dir/pub") -ne $(pq_pub_len "$tag") ]]; then
        echo "::error::$pem is not a $(pq_openssl_alg "$tag") private key" >&2
        rm -rf "$dir"; return 1
    fi
    { printf '%s' "$tag"; openssl dgst -sha512 -binary "$dir/pub" | head -c 8; cat "$dir/pub"; } | base64 -w0
    rm -rf "$dir"
}

# pq_keys_hold PUB_FILE PEM...: fails unless every PEM's key line (M8 for the first, S1 for the
# second) is a line of PUB_FILE, the keys clients compile in.
pq_keys_hold() {
    local pub=$1 ml=$2 slh=$3 line
    line=$(pq_key_line M8 "$ml") && grep -qxF -- "$line" "$pub" || return 1
    line=$(pq_key_line S1 "$slh") && grep -qxF -- "$line" "$pub" || return 1
}

# pq_generate TAG PEM: a new private key of TAG's algorithm, written to PEM (mode 600).
pq_generate() {
    (umask 077; openssl genpkey -algorithm "$(pq_openssl_alg "$1")" -out "$2" 2>/dev/null)
}

# pq_check_key_algorithm TAG PEM: fails unless PEM holds a key of TAG's algorithm.
pq_check_key_algorithm() {
    # Read whole: a reader that stops early kills openssl with SIGPIPE, which pipefail reports.
    local text
    text=$(openssl pkey -in "$2" -noout -text 2>/dev/null) || return 1
    [[ "${text%%$'\n'*}" == "$(pq_openssl_alg "$1") Private-Key:" ]]
}

# pq_sign MANIFEST TRUSTED_COMMENT ML_DSA_PEM SLH_DSA_PEM OUT: writes the .pqsig to OUT.
pq_sign() {
    local manifest=$1 comment=$2 ml=$3 slh=$4 out=$5 dir tag pem
    pq_check_key_algorithm M8 "$ml" || { echo "::error::the ML-DSA key is not an ML-DSA-87 key" >&2; return 1; }
    pq_check_key_algorithm S1 "$slh" || { echo "::error::the SLH-DSA key is not an SLH-DSA-SHAKE-128f key" >&2; return 1; }
    dir=$(mktemp -d) || return 1
    chmod 700 "$dir"
    if ! { openssl dgst -sha512 -binary "$manifest" && printf '%s' "$comment"; } > "$dir/msg"; then
        echo "::error::could not hash $manifest" >&2
        rm -rf "$dir"; return 1
    fi
    {
        echo "untrusted comment: helixscreen post-quantum signatures"
        echo "trusted comment: $comment"
    } > "$dir/out"
    for tag in M8 S1; do
        [[ $tag == M8 ]] && pem=$ml || pem=$slh
        if ! openssl pkeyutl -sign -inkey "$pem" -rawin -in "$dir/msg" -out "$dir/sig" \
                -pkeyopt "context-string:$PQ_CONTEXT" 2>"$dir/err"; then
            echo "::error::signing $manifest with the $(pq_openssl_alg "$tag") key failed: $(cat "$dir/err")" >&2
            rm -rf "$dir"; return 1
        fi
        if ! openssl pkeyutl -verify -inkey "$pem" -rawin -in "$dir/msg" -sigfile "$dir/sig" \
                -pkeyopt "context-string:$PQ_CONTEXT" >/dev/null 2>&1; then
            echo "::error::the $(pq_openssl_alg "$tag") signature of $manifest does not verify" >&2
            rm -rf "$dir"; return 1
        fi
        local keyline
        keyline=$(pq_key_line "$tag" "$pem") || { rm -rf "$dir"; return 1; }
        # Tag and key id are the first 10 bytes of the decoded key line.
        printf '%s' "$keyline" | base64 -d > "$dir/key" && head -c 10 "$dir/key" > "$dir/line" &&
            cat "$dir/sig" >> "$dir/line" && base64 -w0 "$dir/line" > "$dir/b64" &&
            # The line as written decodes back to the key's tag, id and the signature just verified.
            base64 -d "$dir/b64" | cmp -s - "$dir/line" &&
            tail -c +11 "$dir/line" | cmp -s - "$dir/sig" &&
            { cat "$dir/b64"; echo; } >> "$dir/out" ||
            { echo "::error::could not write the $(pq_openssl_alg "$tag") line of $manifest" >&2
              rm -rf "$dir"; return 1; }
    done
    mv "$dir/out" "$out" || { rm -rf "$dir"; return 1; }
    rm -rf "$dir"
}
