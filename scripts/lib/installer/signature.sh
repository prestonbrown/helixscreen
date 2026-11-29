#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Module: signature
# Checks a channel manifest's minisign signature with helix-verify
#
# Reads: R2_BASE_URL, HTTP_BASE_URL, TMP_DIR, INSTALL_DIR, download_platform,
#        platform, HELIX_RELEASE_PUBKEY
# Writes: _R2_MANIFEST_SIGNATURE, _R2_MANIFEST_SIGNATURE_REASON

# Source guard
[ -n "${_HELIX_SIGNATURE_SOURCED:-}" ] && return 0
_HELIX_SIGNATURE_SOURCED=1

# The verdict on the manifest in _R2_MANIFEST (docs/devel/RELEASE_SIGNING.md § "install.sh"):
#   verified      helix-verify accepted its signature, so its hashes are authentic on any
#                 transport, plain HTTP included
#   refused       a signature is present and does not verify (bad, wrong key, wrong channel,
#                 legacy, malformed); the install stops, and no other channel is tried
#   missing       the channel serves no manifest.json.minisig; warn and go on
#   unverifiable  a signature is present but nothing here can check it (no pin for this
#                 platform, no hash tool, no verifier that matches its pin, or one that will
#                 not run, e.g. a noexec TMP_DIR); warn and go on
# Only a present, wrong signature refuses. Absence and inability warn, as an unsigned
# manifest did before the signature existed.
_R2_MANIFEST_SIGNATURE=""
_R2_MANIFEST_SIGNATURE_REASON=""

# A verifier already checked against its pin in this run, reused for later channels.
_HELIX_VERIFY_BIN=""

# The SHA-256 of helix-verify for a pin platform, or nothing when none is pinned. Each
# release's bundle-installer.sh redefines this from HELIX_VERIFY_PINS, right after this module;
# a bundle made without pins (a local or dev build) keeps this empty table, and every manifest
# it checks is unverifiable.
# Args: pin platform (_helix_verify_platform)
_helix_verify_pin() {
    :
}

# The release platform whose helix-verify runs here. Boards that share one release build
# share its verifier: helix-verify is built once per release platform, not per board.
_helix_verify_platform() {
    case "${download_platform:-${platform:-}}" in
        k1 | ad5x) echo "mips" ;;
        ad5m | cc1) echo "armv7" ;;
        *) echo "${download_platform:-${platform:-}}" ;;
    esac
}

# Copy @1 to @2 and keep it only when its SHA-256 is @3. The copy is what gets hashed and
# run, so a file swapped after the check is never the one executed.
# Returns 0 with an executable @2, 1 with @2 removed.
_helix_verify_take() {
    local src=$1 dest=$2 pin=$3 actual
    rm -f "$dest"
    cp "$src" "$dest" 2>/dev/null || return 1
    actual=$(_sha256_file "$dest")
    if [ "$actual" != "$pin" ]; then
        rm -f "$dest"
        return 1
    fi
    chmod 755 "$dest" 2>/dev/null || true
    return 0
}

# Find a helix-verify whose SHA-256 matches @2 and stage it in TMP_DIR: the existing
# install's own copy first, then a download from R2 over HTTPS, then from the plain-HTTP
# mirror. The download path is content-addressed (verify/<platform>/<sha256>/helix-verify),
# so a pin keeps finding its binary after later releases. A candidate that fails the pin is
# deleted unrun.
# Args: pin platform, pin
# Prints the staged path; returns 1 when no candidate matches.
_helix_verify_fetch() {
    local plat=$1 pin=$2 dest local_bin path
    dest="${TMP_DIR}/helix-verify"
    mkdir -p "$TMP_DIR" 2>/dev/null || return 1

    if [ -n "$_HELIX_VERIFY_BIN" ] && [ -x "$_HELIX_VERIFY_BIN" ] &&
        [ "$(_sha256_file "$_HELIX_VERIFY_BIN")" = "$pin" ]; then
        echo "$_HELIX_VERIFY_BIN"
        return 0
    fi

    local_bin="${INSTALL_DIR:-}/bin/helix-verify"
    if [ -n "${INSTALL_DIR:-}" ] && [ -f "$local_bin" ]; then
        if _helix_verify_take "$local_bin" "$dest" "$pin"; then
            echo "$dest"
            return 0
        fi
        log_info "Ignoring ${local_bin}: it does not match this installer's pinned verifier."
    fi

    path="verify/${plat}/${pin}/helix-verify"
    if check_https_capability; then
        rm -f "$dest.download"
        if download_file "${R2_BASE_URL}/${path}" "$dest.download" 60 &&
            _helix_verify_take "$dest.download" "$dest" "$pin"; then
            rm -f "$dest.download"
            echo "$dest"
            return 0
        fi
        [ -f "$dest.download" ] && log_warn "Discarded a downloaded helix-verify that does not match its pin."
        rm -f "$dest.download"
    fi
    rm -f "$dest.download"
    if download_file_http "${HTTP_BASE_URL}/${path}" "$dest.download" 60 &&
        _helix_verify_take "$dest.download" "$dest" "$pin"; then
        rm -f "$dest.download"
        echo "$dest"
        return 0
    fi
    [ -f "$dest.download" ] && log_warn "Discarded a downloaded helix-verify that does not match its pin."
    rm -f "$dest.download"
    return 1
}

# Judge the manifest in _R2_MANIFEST, fetched for channel @1 over transport @2 ("https" or
# "http"), and set _R2_MANIFEST_SIGNATURE (and _REASON) to its verdict. The signature comes
# over the same transport as the manifest; on plain HTTP the signature is what makes the
# manifest's hashes authentic.
#
# fetch_url ends its output with exactly one newline, which $() strips, and generate-manifest.sh
# writes the manifest with jq, which ends it with exactly one; so the signed bytes are
# _R2_MANIFEST plus one newline.
# Args: channel, transport
_check_manifest_signature() {
    local ch=$1 transport=$2 sig plat pin verifier rc out
    local mf="${TMP_DIR}/manifest-${ch}.json" sf="${TMP_DIR}/manifest-${ch}.json.minisig"
    _R2_MANIFEST_SIGNATURE=""
    _R2_MANIFEST_SIGNATURE_REASON=""

    if [ "$transport" = "https" ]; then
        sig=$(fetch_url "${R2_BASE_URL}/${ch}/manifest.json.minisig") || sig=""
    else
        sig=$(fetch_url_http "${HTTP_BASE_URL}/${ch}/manifest.json.minisig") || sig=""
    fi
    if [ -z "$sig" ]; then
        _R2_MANIFEST_SIGNATURE="missing"
        _R2_MANIFEST_SIGNATURE_REASON="the ${ch} channel serves no manifest.json.minisig"
        return 0
    fi

    plat=$(_helix_verify_platform)
    pin=$(_helix_verify_pin "$plat")
    if [ -z "$pin" ]; then
        _R2_MANIFEST_SIGNATURE="unverifiable"
        _R2_MANIFEST_SIGNATURE_REASON="this installer pins no signature verifier for '${plat}'"
        return 0
    fi
    if [ -z "$(_sha256_file /dev/null)" ]; then
        _R2_MANIFEST_SIGNATURE="unverifiable"
        _R2_MANIFEST_SIGNATURE_REASON="no sha256sum, openssl or python to check the verifier's pin"
        return 0
    fi
    if ! verifier=$(_helix_verify_fetch "$plat" "$pin"); then
        _R2_MANIFEST_SIGNATURE="unverifiable"
        _R2_MANIFEST_SIGNATURE_REASON="no helix-verify matching this installer's pin could be found"
        return 0
    fi
    _HELIX_VERIFY_BIN="$verifier"

    printf '%s\n' "$_R2_MANIFEST" > "$mf" && printf '%s\n' "$sig" > "$sf" || {
        _R2_MANIFEST_SIGNATURE="unverifiable"
        _R2_MANIFEST_SIGNATURE_REASON="cannot write to ${TMP_DIR}"
        return 0
    }

    rc=0
    if [ -n "${HELIX_RELEASE_PUBKEY:-}" ]; then
        out=$("$verifier" manifest "$ch" "$mf" "$sf" --key "$HELIX_RELEASE_PUBKEY" 2>&1) || rc=$?
    else
        out=$("$verifier" manifest "$ch" "$mf" "$sf" 2>&1) || rc=$?
    fi
    rm -f "$mf" "$sf"
    case "$rc" in
        0)
            _R2_MANIFEST_SIGNATURE="verified"
            ;;
        1)
            _R2_MANIFEST_SIGNATURE="refused"
            _R2_MANIFEST_SIGNATURE_REASON="${out:-the signature does not verify}"
            ;;
        *)
            _R2_MANIFEST_SIGNATURE="unverifiable"
            _R2_MANIFEST_SIGNATURE_REASON="helix-verify could not run (exit ${rc})"
            ;;
    esac
    return 0
}

# Apply the verdict on channel @1's manifest: say what it is, and stop the install on a
# refusal. A refusal is final, as in the app: no other channel, mirror or GitHub is tried,
# because a served manifest that fails its signature is an attack or a broken release, and
# both need a person.
# Args: channel
_apply_manifest_signature() {
    local ch=$1
    case "$_R2_MANIFEST_SIGNATURE" in
        verified)
            log_info "Release signature verified (${ch} release list)."
            ;;
        refused)
            log_error "The ${ch} release list's signature was REFUSED: ${_R2_MANIFEST_SIGNATURE_REASON}"
            log_error "Someone may have tampered with the release list or the connection. Nothing"
            log_error "was installed. Install from https://github.com/prestonbrown/helixscreen/releases"
            log_error "on another machine, or report this at https://github.com/prestonbrown/helixscreen/issues"
            exit 1
            ;;
        missing)
            log_warn "Release signature not checked: ${_R2_MANIFEST_SIGNATURE_REASON}."
            ;;
        *)
            log_warn "Release signature not checked: ${_R2_MANIFEST_SIGNATURE_REASON}."
            ;;
    esac
}
