#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Module: signature
# Checks a channel manifest's minisign and post-quantum signatures with helix-verify
#
# Reads: R2_BASE_URL, HTTP_BASE_URL, TMP_DIR, INSTALL_DIR, download_platform,
#        platform, HELIX_RELEASE_PUBKEY, HELIX_RELEASE_PQ_PUBKEYS, HELIX_ALLOW_UNSIGNED
# Writes: _R2_MANIFEST_SIGNATURE, _R2_MANIFEST_SIGNATURE_REASON, _HELIX_VERIFY_BIN

# Source guard
[ -n "${_HELIX_SIGNATURE_SOURCED:-}" ] && return 0
_HELIX_SIGNATURE_SOURCED=1

# The verdict on the manifest in _R2_MANIFEST (docs/devel/RELEASE_SIGNING.md § "install.sh"):
#   verified      helix-verify accepted its signatures, so its hashes are authentic on any
#                 transport, plain HTTP included
#   refused       signatures are present and do not verify (bad, wrong key, wrong channel,
#                 legacy, malformed, a .minisig over 1 KiB or .pqsig over 64 KiB, a manifest
#                 over 4 MiB); the install stops, no other channel tried
#   missing       manifest.json.minisig or manifest.json.pqsig could not be fetched (anything
#                 but HTTP 200, a failed request), or the body is not signature-shaped (a
#                 saved error page)
#   no-verifier   no helix-verify matching the pin could be found or downloaded, or nothing
#                 here can hash one to check it
#   unverifiable  nothing could judge the signature: this platform has no pin (a bundle made
#                 without pins), or the verifier is present but fails a preflight run on
#                 input of our own (a noexec TMP_DIR, a loader failure). Once the preflight
#                 passes, ANY failure on the manifest (a crash included) is a refusal: the
#                 attacker chose that input
# A bundle that pins a verifier for this platform refuses missing and no-verifier too, unless
# HELIX_ALLOW_UNSIGNED=1; unverifiable only warns, as everything but refused does in a bundle
# without pins.
_R2_MANIFEST_SIGNATURE=""
_R2_MANIFEST_SIGNATURE_REASON=""

# A verifier already checked against its pin in this run, reused for later channels.
_HELIX_VERIFY_BIN=""

# The largest manifest helix-verify reads; a bigger one is refused before it is written.
_HELIX_VERIFY_MAX_BYTES=4194304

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

# Whether this bundle pins a verifier for the platform being installed: then a manifest
# that cannot be shown to be signed is refused (_apply_manifest_signature, _release_candidates).
_signature_required() {
    [ -n "$(_helix_verify_pin "$(_helix_verify_platform)")" ]
}

# A minisign signature is four short lines, and a .pqsig about 29 KB; anything past these is
# not one.
_HELIX_MINISIG_MAX_BYTES=1024
_HELIX_PQSIG_MAX_BYTES=65536

# Whether file @1 starts the way both signature files do. Reads the first line with the
# shell itself: the BusyBox on Elegoo's COSMOS image has a head with no -c (#2312).
_signature_shaped() {
    local first=""
    IFS= read -r first < "$1" 2>/dev/null || [ -n "$first" ] || return 1
    case "$first" in
        "untrusted comment: "*) return 0 ;;
    esac
    return 1
}

# Fetch channel @1's manifest.json<@4> (.minisig or .pqsig) over transport @2 into @3, and set
# the verdict when there is none to judge. Returns 0 with a signature-shaped file of at most
# @5 bytes in @3.
#  - Over HTTPS and not fetched: the plain-HTTP mirror is tried. The signature authenticates
#    itself against the manifest already in hand, so its transport adds nothing.
#  - Not fetched (not HTTP 200, a failed request, a full disk): missing.
#  - Not signature-shaped: missing. That covers an error page a wget stand-in saves for a 404
#    and still exits 0 with (the python shim on K2 firmware).
#  - Signature-shaped but over @5 bytes: refused, because the server chose that.
# Args: channel, transport, dest, extension, max bytes
_fetch_signature() {
    local ch=$1 transport=$2 sf=$3 ext=$4 max=$5 base size
    base="$HTTP_BASE_URL"
    [ "$transport" = "https" ] && base="$R2_BASE_URL"
    if ! { download_file_any_tool "${base}/${ch}/manifest.json${ext}" "$sf" ||
        { [ "$transport" = "https" ] &&
            download_file_any_tool "${HTTP_BASE_URL}/${ch}/manifest.json${ext}" "$sf"; }; } ||
        [ ! -s "$sf" ] || ! _signature_shaped "$sf"; then
        rm -f "$sf"
        _R2_MANIFEST_SIGNATURE="missing"
        _R2_MANIFEST_SIGNATURE_REASON="could not fetch the ${ch} channel's manifest.json${ext} (not served, or the request failed)"
        return 1
    fi
    size=$(wc -c < "$sf" | tr -d ' ')
    if [ "${size:-0}" -gt "$max" ]; then
        rm -f "$sf"
        _R2_MANIFEST_SIGNATURE="refused"
        _R2_MANIFEST_SIGNATURE_REASON="the ${ch} channel's manifest.json${ext} is ${size} bytes, larger than any signature"
        return 1
    fi
    return 0
}

# Both signature files of channel @1 over transport @2 into @3 (.minisig) and @4 (.pqsig), as
# _fetch_signature judges each; returns 0 only with both.
# Args: channel, transport, minisig dest, pqsig dest
_fetch_signatures() {
    _fetch_signature "$1" "$2" "$3" .minisig "$_HELIX_MINISIG_MAX_BYTES" &&
        _fetch_signature "$1" "$2" "$4" .pqsig "$_HELIX_PQSIG_MAX_BYTES"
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
        if download_file_any_tool "${R2_BASE_URL}/${path}" "$dest.download" &&
            _helix_verify_take "$dest.download" "$dest" "$pin"; then
            rm -f "$dest.download"
            echo "$dest"
            return 0
        fi
        [ -f "$dest.download" ] && log_warn "Discarded a downloaded helix-verify that does not match its pin."
        rm -f "$dest.download"
    fi
    if download_file_any_tool "${HTTP_BASE_URL}/${path}" "$dest.download" &&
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
# over the manifest's transport, or the plain-HTTP mirror when HTTPS fails (_fetch_signature);
# on plain HTTP the signature is what makes the manifest's hashes authentic.
#
# fetch_url ends its output with exactly one newline, which $() strips, and generate-manifest.sh
# writes the manifest with jq, which ends it with exactly one; so the signed bytes are
# _R2_MANIFEST plus one newline.
# Args: channel, transport
_check_manifest_signature() {
    local ch=$1 transport=$2 plat pin verifier rc out
    local mf="${TMP_DIR}/manifest-${ch}.json" sf="${TMP_DIR}/manifest-${ch}.json.minisig"
    local pf="${TMP_DIR}/manifest-${ch}.json.pqsig"
    _R2_MANIFEST_SIGNATURE=""
    _R2_MANIFEST_SIGNATURE_REASON=""
    mkdir -p "$TMP_DIR" 2>/dev/null || true

    plat=$(_helix_verify_platform)
    pin=$(_helix_verify_pin "$plat")
    if [ -z "$pin" ]; then
        # Nothing here can judge a signature; only say whether the channel serves one.
        if _fetch_signatures "$ch" "$transport" "$sf" "$pf"; then
            _R2_MANIFEST_SIGNATURE="unverifiable"
            _R2_MANIFEST_SIGNATURE_REASON="this installer pins no signature verifier for '${plat}'"
        fi
        rm -f "$sf" "$pf"
        return 0
    fi
    if [ -z "$(_sha256_file /dev/null)" ]; then
        _R2_MANIFEST_SIGNATURE="no-verifier"
        _R2_MANIFEST_SIGNATURE_REASON="no sha256sum, openssl or python to check the verifier's pin"
        return 0
    fi
    if ! verifier=$(_helix_verify_fetch "$plat" "$pin"); then
        _R2_MANIFEST_SIGNATURE="no-verifier"
        _R2_MANIFEST_SIGNATURE_REASON="no helix-verify matching this installer's pin could be found"
        return 0
    fi
    # Does it run at all, on input that is ours? Only a failure here is "cannot run". It runs
    # before anything the server sent is written, so no download can make it fail.
    rc=0
    out=$("$verifier" version-compare 1.0.0 1.0.0 2>&1) || rc=$?
    if [ "$rc" != 0 ] || [ "$out" != 0 ]; then
        _R2_MANIFEST_SIGNATURE="unverifiable"
        _R2_MANIFEST_SIGNATURE_REASON="helix-verify at ${verifier} could not run (exit ${rc}${out:+: $(printf '%s' "$out" | head -n 1)})"
        return 0
    fi
    _HELIX_VERIFY_BIN="$verifier"

    if ! _fetch_signatures "$ch" "$transport" "$sf" "$pf"; then
        rm -f "$sf" "$pf"
        return 0
    fi

    # From here every failure is the input's doing, so each one refuses.
    if [ "${#_R2_MANIFEST}" -gt "$_HELIX_VERIFY_MAX_BYTES" ]; then
        rm -f "$sf" "$pf"
        _R2_MANIFEST_SIGNATURE="refused"
        _R2_MANIFEST_SIGNATURE_REASON="the release list is larger than ${_HELIX_VERIFY_MAX_BYTES} bytes, more than any real one"
        return 0
    fi
    if ! printf '%s\n' "$_R2_MANIFEST" > "$mf"; then
        rm -f "$mf" "$sf" "$pf"
        _R2_MANIFEST_SIGNATURE="refused"
        _R2_MANIFEST_SIGNATURE_REASON="the release list could not be written to ${TMP_DIR} to check it"
        return 0
    fi

    rc=0
    if [ -n "${HELIX_RELEASE_PUBKEY:-}${HELIX_RELEASE_PQ_PUBKEYS:-}" ]; then
        # helix-verify refuses one without the other (exit 2, refused below).
        log_warn "HELIX_RELEASE_PUBKEY / HELIX_RELEASE_PQ_PUBKEYS are set: trusting those keys instead of the release keys built into helix-verify."
        out=$("$verifier" manifest "$ch" "$mf" "$sf" "$pf" --key "${HELIX_RELEASE_PUBKEY:-}" \
            --pq-keys "${HELIX_RELEASE_PQ_PUBKEYS:-}" 2>&1) || rc=$?
    else
        out=$("$verifier" manifest "$ch" "$mf" "$sf" "$pf" 2>&1) || rc=$?
    fi
    rm -f "$mf" "$sf" "$pf"
    case "$rc" in
        0)
            _R2_MANIFEST_SIGNATURE="verified"
            ;;
        1)
            _R2_MANIFEST_SIGNATURE="refused"
            _R2_MANIFEST_SIGNATURE_REASON="${out:-the signature does not verify}"
            ;;
        *)
            _R2_MANIFEST_SIGNATURE="refused"
            _R2_MANIFEST_SIGNATURE_REASON="helix-verify failed on this release list (exit ${rc}${out:+: $(printf '%s' "$out" | head -n 1)})"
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
        missing | no-verifier)
            if ! _signature_required; then
                log_warn "Release signature not checked: ${_R2_MANIFEST_SIGNATURE_REASON}."
            elif [ "${HELIX_ALLOW_UNSIGNED:-0}" = "1" ]; then
                log_warn "Release signature not checked: ${_R2_MANIFEST_SIGNATURE_REASON}."
                log_warn "Going on unverified because HELIX_ALLOW_UNSIGNED=1."
            else
                _refuse_unsigned "${_R2_MANIFEST_SIGNATURE_REASON}"
            fi
            ;;
        *)
            log_warn "Release signature not checked: ${_R2_MANIFEST_SIGNATURE_REASON}."
            ;;
    esac
}

# Stop an install that this bundle can check but could not: no signature, no manifest, no
# verifier. Exits.
# Args: reason
_refuse_unsigned() {
    log_error "Cannot verify the release: $1."
    log_error "This installer checks every release's signature and installs nothing it"
    log_error "cannot check. Try again later, or install from"
    log_error "https://github.com/prestonbrown/helixscreen/releases on another machine."
    log_error "To install without the check (not recommended): HELIX_ALLOW_UNSIGNED=1 sh install.sh ..."
    exit 1
}

# The version installed in INSTALL_DIR, from its release_info.json; empty when unknown.
_installed_release_version() {
    [ -f "${INSTALL_DIR:-}/release_info.json" ] || return 0
    parse_json_string_field version < "$INSTALL_DIR/release_info.json"
}

# The gate _release_candidates applies to the release an install resolved, once the manifest
# is in hand. Exits on a refusal.
#  - With no --version (latest), a bundle that pins a verifier needs a signed manifest that
#    covers the version: no manifest, a GitHub-fallback version, or a version the verified
#    manifest does not list is refused, unless HELIX_ALLOW_UNSIGNED=1.
#  - An --update to latest refuses a verified manifest older than the installed release.
#    --version still goes back on purpose.
# Args: release tag, manifest_ok (true/false)
_check_resolved_release() {
    local version=$1 manifest_ok=$2 installed mver order
    [ "${_VERSION_IS_LATEST:-false}" = true ] || return 0

    if [ "$manifest_ok" != true ] && _signature_required; then
        if [ "${HELIX_ALLOW_UNSIGNED:-0}" = "1" ]; then
            log_warn "No signed release list covers ${version}; going on unverified because HELIX_ALLOW_UNSIGNED=1."
        else
            _refuse_unsigned "no signed release list covers ${version}"
        fi
    fi

    [ "${update_mode:-false}" = true ] && [ "$manifest_ok" = true ] &&
        [ "${_R2_MANIFEST_SIGNATURE:-}" = verified ] && [ -n "$_HELIX_VERIFY_BIN" ] || return 0
    installed=$(_installed_release_version)
    [ -n "$installed" ] || return 0
    mver=$(echo "$_R2_MANIFEST" | parse_manifest_version)
    order=$("$_HELIX_VERIFY_BIN" version-compare "$mver" "$installed" 2>/dev/null) || return 0
    if [ "$order" = "-1" ]; then
        log_warn "HelixScreen ${installed} is already newer than the ${R2_CHANNEL} channel's latest (${mver}); nothing to do."
        log_warn "To go back to ${mver} on purpose: sh install.sh --update --version v${mver#v}"
        exit 0
    fi
}

# After the confirm point and before anything on the printer changes: fetch the release list
# the download will use and judge it, so a refusal, or an --update with nothing newer, stops
# the install while the machine is still untouched. download_release reuses the judged list.
# Args: version, download platform
# shellcheck disable=SC2034  # fills _release_candidates' scope and CLEANUP_TMP (common.sh)
verify_release_before_changes() {
    local zip_filename tar_filename zip_r2 tar_r2 zip_gh tar_gh zip_http tar_http
    local zip_sha tar_sha manifest_ok
    [ -z "${local_tarball:-}" ] && [ -z "${package_dir:-}" ] || return 0
    mkdir -p "$TMP_DIR"
    CLEANUP_TMP=true
    _release_candidates "$(_release_tag "$1")" "$(get_release_platform "$2")"
}
