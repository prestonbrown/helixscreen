#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Module: release
# Release download and extraction
#
# Reads: GITHUB_REPO, TMP_DIR, INSTALL_DIR, SUDO, MIGRATE_FROM_DIR,
#        HELIX_MOD_PAYLOAD, HOST_MOD_ROOT (payload supersession sweep)
# Writes: CLEANUP_TMP, BACKUP_CONFIG, BACKUP_ENV

# Source guard
[ -n "${_HELIX_RELEASE_SOURCED:-}" ] && return 0
_HELIX_RELEASE_SOURCED=1

# The manifest signature check (_check_manifest_signature), and helix_wget
# (download_file_any_tool). The bundled installer carries both as modules of their own;
# sourced on its own, this file brings them along.
if [ -z "${_HELIX_BUNDLED_INSTALLER:-}" ]; then
    # shellcheck disable=SC3028  # BASH_SOURCE under bash (the tests); LIB_DIR under ash
    _helix_release_sh="${BASH_SOURCE:-${LIB_DIR:-scripts/lib/installer}/release.sh}"
    # No dirname: a caller may source this with a PATH that has nothing but the shell.
    case "$_helix_release_sh" in
        */*) _helix_release_sh="${_helix_release_sh%/*}" ;;
        *) _helix_release_sh="." ;;
    esac
    # shellcheck source=scripts/lib/installer/signature.sh
    . "$_helix_release_sh/signature.sh"
    # shellcheck source=scripts/lib/installer/helix_print_conf.sh
    . "$_helix_release_sh/helix_print_conf.sh"
fi

# R2 CDN configuration (overridable via environment)
: "${R2_BASE_URL:=https://releases.helixscreen.org}"
# Whether R2_CHANNEL arrived from the environment (as opposed to the default
# below). resolve_update_channel() must not override the operator's choice.
_R2_CHANNEL_FROM_ENV="${R2_CHANNEL:+yes}"
: "${R2_CHANNEL:=stable}"

# Plain HTTP endpoint for systems without SSL (K1, AD5M BusyBox wget)
: "${HTTP_BASE_URL:=http://dl.helixscreen.org}"

# Cached manifest from R2 (set by get_latest_version, consumed by download_release)
_R2_MANIFEST=""

# True when the version being installed is the channel's latest, resolved by
# get_latest_version rather than named by --version, a local archive or a package
# (main.sh sets it). signature.sh's _check_resolved_release holds such an install
# to the signed manifest.
_VERSION_IS_LATEST=false

# Which transport delivered _R2_MANIFEST ("https" or "http"). A hash read from
# the plain-HTTP mirror is integrity-only — it travelled the same channel the
# archive will — so download_release warns instead of claiming authenticity,
# unless the manifest's signature verified (_R2_MANIFEST_SIGNATURE, signature.sh).
_R2_MANIFEST_TRANSPORT=""

# Which archive format is in use for this install. Set by download_release() or
# use_local_tarball() based on what was found/provided. Consumed by
# extract_release() and validate_tarball() to dispatch to the right tooling.
# Values: "zip" (preferred), "tar.gz" (legacy fallback), or "tree": an
# already-extracted package (use_package_tree), at _ARCHIVE_TREE.
_ARCHIVE_FORMAT="tar.gz"
_ARCHIVE_TREE=""

# Version tag and platform of a DOWNLOADED archive, recorded by download_release()
# after it normalizes the version. When set, the staged file carries them
# (helixscreen-<plat>-<ver>.zip) so a kept or aborted download shows which build
# it is. Empty by default so every other path (--local installs, tests that
# pre-stage an archive) keeps the bare helixscreen.<ext> name.
_ARCHIVE_VERSION=""
_ARCHIVE_PLATFORM=""

# Resolve the staged archive path in TMP_DIR for the current format. Versioned
# only when download_release() has recorded a platform+version; bare otherwise.
_archive_tmp_path() {
    local stem="helixscreen"
    if [ "${_ARCHIVE_FORMAT:-}" = tree ]; then
        echo "$_ARCHIVE_TREE"
        return 0
    fi
    if [ -n "${_ARCHIVE_PLATFORM:-}" ] && [ -n "${_ARCHIVE_VERSION:-}" ]; then
        stem="helixscreen-${_ARCHIVE_PLATFORM}-${_ARCHIVE_VERSION}"
    fi
    case "${_ARCHIVE_FORMAT:-tar.gz}" in
        zip) echo "${TMP_DIR}/${stem}.zip" ;;
        *)   echo "${TMP_DIR}/${stem}.tar.gz" ;;
    esac
}

# Detect whether `curl` is curl proper, with the flags we pass it. Creality K1
# firmware ships libhv's example client as /usr/bin/curl: it answers to the name,
# prints "curl version 1.0.0" and rejects -s, -S, -L, -o and -f. Real curl's first
# --version output starts "curl <digit>...". Shell builtins only, so it holds on
# a PATH with no head or grep. Cache the result so we only probe once.
_REAL_CURL=""
_has_real_curl() {
    if [ -z "$_REAL_CURL" ]; then
        _REAL_CURL=no
        if command -v curl >/dev/null 2>&1; then
            case "$(curl --version 2>/dev/null)" in
                "curl "[0-9]*) _REAL_CURL=yes ;;
            esac
        fi
    fi
    [ "$_REAL_CURL" = "yes" ]
}

# User-Agent for every request the installer makes. Our CDN front returns HTTP
# 403 to the default Python-urllib/x.y UA, so anything backed by urllib must
# override it -- including a system `wget` that is secretly a python shim, which
# is what some K2 firmware ships in place of the removed BusyBox applet.
# The fetch helpers and download_file_any_tool pass it to curl and wget as well;
# download_file and download_file_http do not, because a shim that rejects -U
# would turn a working 60MB transfer into a retry, and their callers already
# fall through to the next candidate URL.
_INSTALLER_UA="helixscreen-installer/1.0"

# Core python urllib GET (fallback when curl/wget unavailable). Writes the
# response to DEST, or to stdout when DEST is "-". Sends a non-default
# User-Agent so the CDN doesn't 403 us (it rejects the urllib default).
# Returns non-zero on any error. Args: url dest("-"=stdout) [max_seconds]
# NOTE: urllib's timeout is a per-socket-operation (inactivity) timeout, not a
# total transfer deadline, and min_speed CDN fail-fast is not honored here.
_py_get() {
    _has_python || return 1
    HELIX_PY_URL="$1" HELIX_PY_DEST="$2" HELIX_PY_UA="$_INSTALLER_UA" \
        HELIX_PY_TIMEOUT="${3:-300}" "$_PY_BIN" - <<'PYEOF'
import os, sys, urllib.request, shutil
url = os.environ["HELIX_PY_URL"]
dest = os.environ["HELIX_PY_DEST"]
ua = os.environ["HELIX_PY_UA"]
try:
    timeout = float(os.environ.get("HELIX_PY_TIMEOUT", "300"))
except ValueError:
    timeout = 300.0
try:
    req = urllib.request.Request(url, headers={"User-Agent": ua})
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        if dest == "-":
            shutil.copyfileobj(resp, sys.stdout.buffer)
        else:
            with open(dest, "wb") as out:
                shutil.copyfileobj(resp, out)
except Exception:
    sys.exit(1)
PYEOF
}

# Fetch a URL to stdout via python urllib. Args: url
_py_fetch() { _py_get "$1" "-" 15; }

# Download a URL to a file via python urllib. Args: url dest [max_seconds]
_py_download() { _py_get "$1" "$2" "${3:-300}"; }

# Test a zip archive for validity via python zipfile (fallback when unzip
# unavailable). Returns non-zero if the archive is missing or corrupt.
# Args: archive
_py_unzip_test() {
    _has_python || return 1
    HELIX_PY_ZIP="$1" "$_PY_BIN" - <<'PYEOF'
import os, sys, zipfile
path = os.environ["HELIX_PY_ZIP"]
try:
    with zipfile.ZipFile(path) as zf:
        if zf.testzip() is not None:
            sys.exit(1)
except Exception:
    sys.exit(1)
PYEOF
}

# Extract a zip archive into a destination directory via python zipfile
# (fallback when unzip unavailable). Restores unix permission bits from each
# entry's external_attr (extractall does NOT preserve them); files under a
# bin/ path are forced owner-executable so helixscreen/bin/helix-screen ends up
# runnable even when the zip carries no mode bits. Args: archive destdir
_py_unzip_extract() {
    _has_python || return 1
    HELIX_PY_ZIP="$1" HELIX_PY_DESTDIR="$2" "$_PY_BIN" - <<'PYEOF'
import os, sys, stat, zipfile
path = os.environ["HELIX_PY_ZIP"]
destdir = os.environ["HELIX_PY_DESTDIR"]
try:
    with zipfile.ZipFile(path) as zf:
        for info in zf.infolist():
            zf.extract(info, destdir)
            # Directory entries: nothing to chmod.
            if info.filename.endswith("/"):
                continue
            target = os.path.join(destdir, info.filename)
            # Restore unix permission bits from the zip's external_attr
            # (extractall/extract do NOT preserve them).
            mode = (info.external_attr >> 16) & 0o777
            if mode:
                os.chmod(target, mode)
            # Ensure files under the top-level bin/ are owner-executable, even
            # when the zip carried no exec bit (e.g. bin/helix-screen stored as
            # 0644 or with no mode bits at all). Anchored to a leading "bin/"
            # component so unrelated nested dirs named "bin" aren't affected.
            parts = info.filename.split("/")
            if len(parts) > 1 and parts[0] == "bin":
                st = os.stat(target)
                os.chmod(target, st.st_mode | stat.S_IXUSR)
except Exception:
    sys.exit(1)
PYEOF
}

# One wget-to-stdout attempt, preferring our own User-Agent. BusyBox wget
# (v1.31+) and GNU wget both take -U; a shim that does not is retried bare so a
# rejected flag never looks like an unreachable host. Prints nothing on failure.
_wget_fetch() {
    local url=$1 out=""
    out=$(helix_wget -qO- --timeout=10 -U "$_INSTALLER_UA" "$url" 2>/dev/null) || out=""
    [ -n "$out" ] || out=$(helix_wget -qO- --timeout=10 "$url" 2>/dev/null) || out=""
    printf '%s' "$out"
}

# Fetch a URL to stdout with curl, wget, or python, in that order.
#
# Unlike the download helpers -- whose callers retry the next candidate URL --
# these have no caller-side retry, so an empty result here reads as "the CDN is
# down" and silently costs the manifest, and with it SHA256 verification. So
# each transport falls through to the next when it produces nothing rather than
# committing to whichever binary happens to exist. That is what rescues a device
# whose `wget` is a python urllib shim (some K2 firmware): however such a
# stand-in fails -- our CDN 403s the default Python-urllib UA, and a shim need
# not honor -U -- _py_fetch still gets through with the right UA.
# Returns non-zero when every transport failed.
fetch_url() {
    local url=$1 out=""
    if _has_real_curl; then
        out=$(curl -sSL --connect-timeout 10 -A "$_INSTALLER_UA" "$url" 2>/dev/null) || out=""
    fi
    if [ -z "$out" ] && command -v wget >/dev/null 2>&1; then
        out=$(_wget_fetch "$url")
    fi
    if [ -z "$out" ] && _has_python; then
        out=$(_py_fetch "$url") || out=""
    fi
    [ -n "$out" ] || return 1
    printf '%s\n' "$out"
}

# Fetch a URL via plain HTTP (for systems without SSL support)
# Prefers wget (BusyBox wget handles HTTP fine but not HTTPS)
fetch_url_http() {
    local url=$1 out=""
    if command -v wget >/dev/null 2>&1; then
        out=$(_wget_fetch "$url")
    fi
    if [ -z "$out" ] && _has_real_curl; then
        out=$(curl -sSL --connect-timeout 10 -A "$_INSTALLER_UA" "$url" 2>/dev/null) || out=""
    fi
    if [ -z "$out" ] && _has_python; then
        out=$(_py_fetch "$url") || out=""
    fi
    [ -n "$out" ] || return 1
    printf '%s\n' "$out"
}

# Download a file via plain HTTP (for systems without SSL support)
# Args: url dest [max_seconds]
download_file_http() {
    local url=$1 dest=$2 max_secs=${3:-300}
    if command -v wget >/dev/null 2>&1; then
        if [ -t 2 ]; then
            helix_wget --timeout="$max_secs" -O "$dest" "$url" && \
                [ -f "$dest" ] && [ -s "$dest" ]
        else
            helix_wget -q --timeout="$max_secs" -O "$dest" "$url" && \
                [ -f "$dest" ] && [ -s "$dest" ]
        fi
    elif _has_real_curl; then
        download_file "$url" "$dest" "$max_secs"
    elif _has_python; then
        _py_download "$url" "$dest" "$max_secs" && [ -f "$dest" ] && [ -s "$dest" ]
    else
        return 1
    fi
}

# Download a URL to a file
# Returns 0 on success (file exists and is non-empty), non-zero on failure
# Sets _DOWNLOAD_HTTP_CODE to the HTTP status (curl only, empty for wget)
# Args: url dest [max_seconds] [min_speed_bps]
#   max_seconds:  total transfer timeout (default 300)
#   min_speed_bps: abort if average speed stays below this for 20s (default 0 = disabled)
#                  Set to e.g. 51200 (50 KB/s) for CDN attempts so a slow CDN
#                  fails fast and the caller can fall through to a better source.
_DOWNLOAD_HTTP_CODE=""
download_file() {
    local url=$1 dest=$2 max_secs=${3:-300} min_speed=${4:-0}
    _DOWNLOAD_HTTP_CODE=""
    if _has_real_curl; then
        local http_code progress_flag speed_flags
        if [ -t 2 ]; then
            progress_flag="--progress-bar"
        else
            progress_flag="-s"
        fi
        # Speed floor: abort if average speed stays below min_speed for 20 consecutive
        # seconds. Lets a slow CDN fail fast so we can fall through to GitHub.
        if [ "${min_speed:-0}" -gt 0 ] 2>/dev/null; then
            speed_flags="--speed-limit ${min_speed} --speed-time 20"
        else
            speed_flags=""
        fi
        # Note: progress output goes to stderr naturally (no 2>&1).
        # The \n before %{http_code} ensures it's on its own line for tail -1.
        http_code=$(curl -SL \
            --connect-timeout 30 \
            --max-time "$max_secs" \
            $progress_flag \
            $speed_flags \
            -w "\n%{http_code}" \
            -o "$dest" \
            "$url") || true
        http_code=$(printf '%s' "$http_code" | tail -1)
        _DOWNLOAD_HTTP_CODE="$http_code"
        [ "$http_code" = "200" ] && [ -f "$dest" ] && [ -s "$dest" ]
    elif command -v wget >/dev/null 2>&1; then
        # wget has no built-in speed floor; rely on max_secs being short for CDN calls.
        if [ -t 2 ]; then
            helix_wget --timeout="$max_secs" -O "$dest" "$url" && \
                [ -f "$dest" ] && [ -s "$dest" ]
        else
            helix_wget -q --timeout="$max_secs" -O "$dest" "$url" && \
                [ -f "$dest" ] && [ -s "$dest" ]
        fi
    elif _has_python; then
        # urllib can't honor min_speed (no speed floor); rely on max_secs.
        if _py_download "$url" "$dest" "$max_secs" && [ -f "$dest" ] && [ -s "$dest" ]; then
            _DOWNLOAD_HTTP_CODE="200"
            return 0
        fi
        return 1
    else
        return 1
    fi
}

# Download a small file (a signature, the verifier) to @2, trying curl, wget and python in
# turn until one succeeds, as fetch_url does, so a device whose curl cannot reach HTTPS while
# its wget or python can still gets the file. Only an HTTP success counts: curl -f, wget and
# urllib all fail on an error status. Each tool gets one try with a short timeout
# (_SMALL_DOWNLOAD_TIMEOUT: curl's connect, wget's and urllib's per operation; helix_wget
# stops GNU wget's 20 retries), so a blackholed host costs about 40 s per URL, not
# minutes. Args: url dest
_SMALL_DOWNLOAD_TIMEOUT=10
download_file_any_tool() {
    local url=$1 dest=$2 t=$_SMALL_DOWNLOAD_TIMEOUT
    rm -f "$dest"
    if _has_real_curl &&
        curl -fsSL --connect-timeout "$t" --max-time 60 -A "$_INSTALLER_UA" \
            -o "$dest" "$url" 2>/dev/null && [ -s "$dest" ]; then
        return 0
    fi
    rm -f "$dest"
    if command -v wget >/dev/null 2>&1; then
        # A wget that rejects -U (an old BusyBox, a shim) gets one bare retry.
        if { helix_wget -q -T "$t" -U "$_INSTALLER_UA" -O "$dest" "$url" 2>/dev/null ||
            helix_wget -q -T "$t" -O "$dest" "$url" 2>/dev/null; } && [ -s "$dest" ]; then
            return 0
        fi
        rm -f "$dest"
    fi
    if _has_python && _py_download "$url" "$dest" "$t" && [ -s "$dest" ]; then
        return 0
    fi
    rm -f "$dest"
    return 1
}

# Extract the value of a JSON string field from stdin. Args: key
#
# Splitting on '"' and comparing whole fields is what keeps this correct on
# single-line JSON. A greedy `.*"key"[^"]*"\(...\)"` regex resolves to the LAST
# occurrence on a line, so on a one-line release payload it returns a fragment
# of the release notes instead of the field. The GitHub API serves exactly that
# to any client sending no Accept header, which is every python urllib caller
# (our own _py_fetch, and the python wget shim Creality ships on the K2).
# Escaped quotes inside a string value cannot produce a false hit either, since
# \"key\" splits to the field `key\`, which is not equal to `key`. First match
# wins. awk is present on every target (BusyBox included).
parse_json_string_field() {
    awk -v key="$1" '
        {
            n = split($0, p, "\"")
            for (i = 1; i <= n - 2; i++) {
                if (p[i] == key && p[i+1] ~ /^[ \t]*:[ \t]*$/) {
                    print p[i+2]
                    exit
                }
            }
        }
    '
}

# Extract "version" value from manifest JSON on stdin
parse_manifest_version() {
    parse_json_string_field version
}

# The channel the app follows for stored /update/channel @1: an unknown value is
# stable. UpdateChecker::effective_channel is the same rule;
# tests/fixtures/update_channel_mapping.tsv pins both. Prints stable|beta|dev.
helix_effective_channel() {
    case "$1" in
        1) echo beta ;;
        2) echo dev ;;
        *) echo stable ;;
    esac
}

# Extract the value of a JSON integer field from stdin. Args: key
#
# Prints the number, or nothing when the key is absent or its value is not a
# bare integer. Unquoted values ride in the same quote-split field as the colon
# ("channel": 1, splits to `channel` + `: 1,`), so the digits are trimmed out
# of that field rather than read from the next one. First match wins, and the
# key/value pair always shares a line, so the line-wise walk of
# parse_json_string_field is enough here too.
parse_json_int_field() {
    awk -v key="$1" '
        {
            n = split($0, p, "\"")
            for (i = 1; i < n; i++) {
                if (p[i] == key && p[i+1] ~ /^[ \t]*:[ \t]*-?[0-9]/) {
                    v = p[i+1]
                    sub(/^[^0-9-]*/, "", v)
                    sub(/[^0-9].*$/, "", v)
                    print v
                    exit
                }
            }
        }
    '
}

# Newest release tag from GitHub's /releases payload on stdin, prereleases
# included. GitHub lists the array newest-first and serializes every entry with
# tag_name ahead of draft and prerelease, so one walk that carries the current
# entry's tag and flags can take the first non-draft prerelease, falling back
# to the first non-draft stable release (what /releases/latest answers) when
# no prerelease exists. Whole-field comparison on quote-split input keeps a
# "prerelease" mentioned inside release prose from counting, per
# parse_json_string_field.
parse_newest_release_tag() {
    awk '
        {
            n = split($0, p, "\"")
            for (i = 1; i < n; i++) {
                if (p[i] == "tag_name" && p[i+1] ~ /^[ \t]*:[ \t]*$/) tag = p[i+2]
                else if (p[i] == "draft") draft = (p[i+1] ~ /:[ \t]*true/)
                else if (p[i] == "prerelease") {
                    if (p[i+1] ~ /:[ \t]*true/) {
                        if (!draft && tag != "") { print tag; done = 1; exit }
                    } else if (!draft && tag != "" && stable == "") {
                        stable = tag
                    }
                }
            }
        }
        END { if (!done && stable != "") print stable }
    '
}

# Set R2_CHANNEL from the installed app's settings, so an update follows the
# channel the user picked in the UI instead of always pulling stable.
#
# The app persists its channel at /update/channel as an int (0=stable,
# 1=beta, 2=dev). config/settings.json is normally a symlink into
# printer_data/config/helixscreen/; reading through it covers both layouts,
# and _config_source_dir also reaches an install mid-migration at its old
# root. An R2_CHANNEL from the environment wins; otherwise the app's own
# mapping applies (helix_effective_channel), and anything unreadable, absent or
# out of range maps back to stable.
resolve_update_channel() {
    if [ "${_R2_CHANNEL_FROM_ENV:-}" = "yes" ]; then
        log_info "Update channel: ${R2_CHANNEL} (R2_CHANNEL set in environment)"
        return 0
    fi

    local settings num=""
    settings="$(_config_source_dir)/config/settings.json"

    if [ -f "$settings" ]; then
        num=$(parse_json_int_field channel < "$settings" 2>/dev/null) || num=""
    fi

    R2_CHANNEL=$(helix_effective_channel "$num")
    case "$num" in
        0 | 1 | 2) _R2_CHANNEL_FROM_SETTINGS=yes ;;
    esac
    log_info "Update channel: ${R2_CHANNEL} (read from ${settings})"
}

# The channel this run installs onto, when nothing else has decided it: on a
# fresh install or one with no settings.json, an alpha (vX.Y.Z-alpha.N, which
# only the dev channel publishes) is a dev install and any other prerelease
# version (a '-' suffix) a beta install, and the channel written into
# moonraker.conf must follow it. A beta
# or dev R2_CHANNEL from the environment is the operator naming it outright.
# _R2_CHANNEL_TO_SEED tells seed_update_channel to persist it for the app,
# which never replaces a channel settings.json already names.
# Args: the version tag this run settled on
match_channel_to_version() {
    if [ "${_R2_CHANNEL_FROM_ENV:-}" = "yes" ]; then
        case "$R2_CHANNEL" in
            beta | dev) _R2_CHANNEL_TO_SEED=yes ;;
        esac
        return 0
    fi
    [ "${_R2_CHANNEL_FROM_SETTINGS:-}" = "yes" ] && return 0
    case "$1" in
        *-alpha*)
            R2_CHANNEL=dev
            _R2_CHANNEL_TO_SEED=yes
            log_info "Update channel: dev (${1} is an alpha)"
            ;;
        *-*)
            R2_CHANNEL=beta
            _R2_CHANNEL_TO_SEED=yes
            log_info "Update channel: beta (${1} is a prerelease)"
            ;;
    esac
}

# Extract the version from a release tarball path. Args: path or basename.
# Prints nothing when the name carries no version, which is how the
# unversioned helixscreen-<plat>.zip layout is detected.
#
# Platform names and versions both carry hyphens (android-arm64,
# v1.1.0-beta.1), so the version is whatever follows the last '-v<digit>'.
parse_tarball_version() {
    echo "$1" | sed -n 's/.*helixscreen-.*-\(v[0-9][0-9A-Za-z.+-]*\)\.tar\.gz$/\1/p'
}

# Extract one string field from a platform's block of the manifest's assets
# object on stdin. Args: platform key
#
# Whole-field comparison (rather than regex) is what keeps "sha256" from also
# matching "zip_sha256", and "pi" from matching "pi32". Works on both the
# pretty-printed manifest jq emits and a compact one-line variant.
parse_manifest_platform_field() {
    awk -v plat="$1" -v key="$2" '
        {
            n = split($0, p, "\"")
            hit = 0
            for (i = 1; i <= n; i++) {
                if (p[i] == plat) { inblk = 1; hit = 1; continue }
                if (inblk && p[i] == key) { print p[i+2]; exit }
            }
            # Left the platform object without finding the key.
            if (inblk && !hit && index($0, "}")) inblk = 0
        }
    '
}

# Extract platform asset URL from manifest JSON on stdin. Args: platform
parse_manifest_platform_url() {
    parse_manifest_platform_field "$1" url
}

# Extract a platform's SHA256 from manifest JSON on stdin.
# Args: platform [zip]   - "zip" reads zip_sha256, anything else reads sha256.
# Prints the hex digest, or nothing when the manifest has no hash for it.
parse_manifest_platform_sha256() {
    local platform=$1 kind=${2:-tar}
    local key="sha256"
    [ "$kind" = "zip" ] && key="zip_sha256"
    parse_manifest_platform_field "$platform" "$key"
}

# Print the lowercase SHA256 of a file, or nothing when this system has no way
# to hash. Callers MUST treat empty as "unverifiable", never as "verified".
# BusyBox ships sha256sum on every platform we support, but old/minimal builds
# can omit the applet, hence the openssl and python fallbacks.
_sha256_file() {
    local f=$1 out=""
    if command -v sha256sum >/dev/null 2>&1; then
        out=$(sha256sum "$f" 2>/dev/null | awk '{print $1}')
    elif command -v shasum >/dev/null 2>&1; then
        out=$(shasum -a 256 "$f" 2>/dev/null | awk '{print $1}')
    elif command -v openssl >/dev/null 2>&1; then
        out=$(openssl dgst -sha256 "$f" 2>/dev/null | awk '{print $NF}')
    elif _py_has_module hashlib; then
        out=$("$_PY_BIN" -c 'import hashlib,sys
h = hashlib.sha256()
with open(sys.argv[1], "rb") as fh:
    for chunk in iter(lambda: fh.read(1 << 20), b""):
        h.update(chunk)
print(h.hexdigest())' "$f" 2>/dev/null)
    fi
    printf '%s' "$out" | tr 'A-Z' 'a-z'
}

# Set by _verify_archive_hash when a candidate was dropped purely for lack of a
# hash on the plain-HTTP transport. download_release reads it to decide whether
# the "everything failed" message should explain the override.
_UNVERIFIED_HTTP_REFUSED=false

# Gate a staged download on its manifest SHA256.
# Args: file expected_sha transport("https"|"http")
# Returns 0 to accept the file, 1 to reject it.
#
# Policy:
#   - hash present + match          -> accept
#   - hash present + mismatch       -> REJECT (always, both transports)
#   - hash present, no hash tool    -> falls through to the transport rule
#   - no hash, transport=https      -> accept; TLS authenticated the bytes
#   - no hash, transport=http       -> REJECT. An unauthenticated download
#     extracted over a live install is remote root on a printer. Overridable
#     with HELIX_ALLOW_UNVERIFIED_HTTP=1 for pinned-version installs on
#     HTTPS-incapable firmware, where no manifest hash exists to check.
#
# The no-hash-over-HTTP rejection is a WARNING, not an error, because it fires
# mid-cascade: the zip and tar.gz candidates carry separate hashes, and a
# release older than the zip-only manifests publishes a hash for one format and
# not the other, so the unhashed candidate is skipped and the next one, which
# has a hash, succeeds. Only download_release's final all-candidates-exhausted
# message spells out the override.
_verify_archive_hash() {
    local file=$1 expected=$2 transport=$3
    local actual

    if [ -n "$expected" ]; then
        actual=$(_sha256_file "$file")
        if [ "$actual" = "$expected" ]; then
            log_info "SHA256 verified ($(basename "$file"))"
            # shellcheck disable=SC2034  # consumed by main.sh (apply_install)
            ARCHIVE_SHA256_VERIFIED=1
            return 0
        fi
        if [ -z "$actual" ]; then
            log_warn "No sha256sum/openssl/python on this system — cannot verify $(basename "$file")."
        else
            log_error "SHA256 MISMATCH for $(basename "$file")"
            log_error "  expected: $expected"
            log_error "  actual:   $actual"
            log_error "The download does not match the release manifest. Refusing to install it."
            return 1
        fi
    fi

    if [ "$transport" = "https" ]; then
        if _signature_required; then
            log_warn "No signed hash for $(basename "$file"); trusting the HTTPS connection alone."
        fi
        return 0
    fi

    # An installer that pins a verifier installs nothing over plain HTTP it cannot hash, and
    # only HELIX_ALLOW_UNSIGNED, its one override, lifts that.
    if _signature_required; then
        if [ "${HELIX_ALLOW_UNSIGNED:-0}" = "1" ]; then
            log_warn "Installing an UNVERIFIED plain-HTTP download (HELIX_ALLOW_UNSIGNED=1)."
            return 0
        fi
        _UNVERIFIED_HTTP_REFUSED=true
        log_warn "Refusing an unverified plain-HTTP download: $(basename "$file")"
        return 1
    fi

    if [ "${HELIX_ALLOW_UNVERIFIED_HTTP:-0}" = "1" ]; then
        log_warn "Installing an UNVERIFIED plain-HTTP download (HELIX_ALLOW_UNVERIFIED_HTTP=1)."
        return 0
    fi
    _UNVERIFIED_HTTP_REFUSED=true
    log_warn "Refusing an unverified plain-HTTP download: $(basename "$file")"
    log_warn "No SHA256 was published for this artifact, and plain HTTP cannot"
    log_warn "authenticate what it delivered — the archive is extracted over the"
    log_warn "live install as root."
    return 1
}

# Populate _R2_MANIFEST if it isn't already. HTTPS first, plain-HTTP mirror
# second (matching get_latest_version's own source order), so an HTTPS-capable
# box gets an authenticated set of hashes even when it later has to fall back
# to the HTTP mirror for the much larger archive.
#
# Each channel's manifest describes only that channel's latest release, so
# given a version the install channel's manifest does not cover, the other
# channels' manifests are tried: a beta pinned with --version on a stable
# install is listed in beta's.
# Args: [version tag the manifest must cover]
# Returns 0 when a manifest (covering that version, if given) is in hand.
_ensure_manifest() {
    local want=${1:-} ch
    if [ -n "$_R2_MANIFEST" ]; then
        if [ -z "$want" ] || _manifest_covers_version "$want"; then
            return 0
        fi
    fi

    if _fetch_channel_manifest "$R2_CHANNEL" &&
        { [ -z "$want" ] || _manifest_covers_version "$want"; }; then
        return 0
    fi
    [ -n "$want" ] || return 1
    for ch in stable beta dev; do
        [ "$ch" = "$R2_CHANNEL" ] && continue
        if _fetch_channel_manifest "$ch" && _manifest_covers_version "$want"; then
            return 0
        fi
    done
    return 1
}

# Fetch one channel's manifest into _R2_MANIFEST / _R2_MANIFEST_TRANSPORT, and check its
# signature (signature.sh) before any hash in it is used: a refused signature ends the
# install here, so no caller goes on to another channel.
# Args: channel
_fetch_channel_manifest() {
    _R2_MANIFEST_SIGNATURE=""
    if check_https_capability; then
        _R2_MANIFEST=$(fetch_url "${R2_BASE_URL}/${1}/manifest.json") || true
        _drop_non_manifest
        if [ -n "$_R2_MANIFEST" ]; then
            _R2_MANIFEST_TRANSPORT="https"
            _judge_fetched_manifest "$1" https
            return 0
        fi
    fi

    _R2_MANIFEST=$(fetch_url_http "${HTTP_BASE_URL}/${1}/manifest.json") || true
    _drop_non_manifest
    if [ -n "$_R2_MANIFEST" ]; then
        _R2_MANIFEST_TRANSPORT="http"
        _judge_fetched_manifest "$1" http
        return 0
    fi
    _R2_MANIFEST_TRANSPORT=""
    return 1
}

# fetch_url hands back whatever body the server sent, an error page for a 403 or 5xx included.
# Only a body with a release version is a manifest; anything else is no manifest, so the next
# transport or channel is tried rather than judging an error page.
_drop_non_manifest() {
    [ -n "$_R2_MANIFEST" ] || return 0
    [ -n "$(echo "$_R2_MANIFEST" | parse_manifest_version)" ] || _R2_MANIFEST=""
}

# Check the signature of the manifest just fetched, unless probe_release is looking ahead: it
# writes nothing before the confirm point, so its manifest stays unjudged and download_release
# fetches and judges its own.
# Args: channel, transport
_judge_fetched_manifest() {
    [ "${_SIGNATURE_DEFERRED:-false}" = true ] && return 0
    _check_manifest_signature "$1" "$2"
    _apply_manifest_signature "$1"
}

# True when the cached manifest describes the exact version being downloaded.
# The channel manifest only ever describes the LATEST release, so an explicit
# `--version vOLD` must not be checked against it — the hashes would be for a
# different build and every candidate would "mismatch".
_manifest_covers_version() {
    local want=$1 mver
    [ -n "$_R2_MANIFEST" ] || return 1
    mver=$(echo "$_R2_MANIFEST" | parse_manifest_version)
    [ -n "$mver" ] || return 1
    case "$mver" in
        v*) ;;
        *) mver="v${mver}" ;;
    esac
    [ "$mver" = "$want" ]
}

# Test a zip archive's integrity with whatever tool can actually do it.
# Echoes "ok" / "corrupt" / "unverifiable" and always returns 0, so callers
# can distinguish "this archive is bad" from "nothing here can check it".
#
# `unzip -t` cannot be the first choice because support for it varies by
# firmware vintage (prestonbrown/helixscreen#993):
#   - BusyBox 1.31.1 (Creality K1, verified on-device) has no -t at all:
#     "unzip: invalid option -- 't'", exit 1. An intact download is then
#     reported as a corrupt archive and every update fails.
#   - BusyBox 1.32+ (verified on 1.36.1, Elegoo Centauri Carbon) does support
#     -t and reports CRC errors correctly.
#   - info-zip (Debian/Pi/desktop) supports -t correctly.
# python3's zipfile.testzip() does a real per-entry CRC check and behaves
# identically everywhere, so it goes first and we never have to probe unzip's
# feature set. It needs zlib as well as zipfile: release zips are deflated, and
# the AD5M's python3.7 is built without zlib, where ZipFile() raises
# "Compression requires the (missing) zlib module" on a perfectly good archive.
_zip_integrity() {
    local archive=$1

    if _py_has_module zipfile zlib; then
        if _py_unzip_test "$archive"; then
            echo "ok"
        else
            echo "corrupt"
        fi
        return 0
    fi

    # No usable python zipfile (absent, or built without zlib -- AD5M).
    # `unzip -l` reads the central directory on both BusyBox and info-zip, so it
    # catches truncation and garbage without ever false-failing a valid archive
    # the way -t does on BusyBox 1.31 and older.
    if command -v unzip >/dev/null 2>&1; then
        if unzip -l "$archive" >/dev/null 2>&1; then
            echo "ok"
        else
            echo "corrupt"
        fi
        return 0
    fi

    echo "unverifiable"
}

# Validate an archive is readable and not truncated.
# Dispatches on the archive's filename extension: *.zip uses the portable
# integrity check above, everything else uses `gunzip -t`. Exits on failure.
# Args: archive_path, context (e.g., "Downloaded " or "Local ")
validate_archive() {
    local archive=$1
    local context=${2:-""}

    case "$archive" in
        *.zip)
            case "$(_zip_integrity "$archive")" in
                corrupt)
                    log_error "${context}file is not a valid zip archive."
                    [ -n "$context" ] && log_error "The ${context}may have been corrupted or incomplete."
                    exit 1
                    ;;
                unverifiable)
                    log_error "${context}file is a zip but neither unzip nor python3 is available to validate it."
                    exit 1
                    ;;
            esac
            ;;
        *)
            if ! gunzip -t "$archive" 2>/dev/null; then
                log_error "${context}file is not a valid gzip archive."
                [ -n "$context" ] && log_error "The ${context}may have been corrupted or incomplete."
                exit 1
            fi
            ;;
    esac

    # Releases should be >1MB — catch truncated downloads that nonetheless
    # parse as valid archives (e.g. an empty zip central directory).
    # Truncation is a question about the file's length, so measure bytes: du
    # reports allocated blocks, which on ZFS read as one block for a file
    # written seconds ago and stay small for a compressible one.
    local size_bytes size_kb
    size_bytes=$(wc -c < "$archive" 2>/dev/null)
    size_kb=$(( ${size_bytes:-0} / 1024 ))
    if [ "${size_kb:-0}" -lt 1024 ]; then
        log_error "${context}file too small (${size_kb}KB). File may be incomplete."
        exit 1
    fi
}

# Backwards-compatible wrapper — new code should call validate_archive.
# UNCALLED_OK: deliberate compatibility alias. Every in-tree caller was moved
# to validate_archive(); the name is kept so an out-of-tree script that sourced
# the modules under the old API keeps working. Covered by test_download_validation.bats.
validate_tarball() {
    validate_archive "$1" "${2:-}"
}

# Check if we can download from HTTPS URLs
# BusyBox wget on AD5M doesn't support HTTPS
check_https_capability() {
    # python urllib with the ssl module reaches HTTPS on python-only systems
    # like recent Creality K2 firmware — treat as HTTPS-capable. (An ssl-less
    # python can still download over the plain-HTTP mirror, so it must NOT be
    # reported HTTPS-capable here.)
    if _py_has_module ssl; then
        return 0
    fi

    # curl with SSL support works (skip BusyBox curl which lacks needed flags)
    if _has_real_curl; then
        # Test if curl can reach HTTPS (quick timeout)
        if curl -sSL --connect-timeout 5 -o /dev/null "https://github.com" 2>/dev/null; then
            return 0
        fi
    fi

    # Check if wget supports HTTPS
    if command -v wget >/dev/null 2>&1; then
        # BusyBox wget outputs "not an http or ftp url" for https
        if wget --help 2>&1 | grep -qi "https"; then
            return 0
        fi
        # Try a test fetch - BusyBox wget fails immediately on https URLs
        if helix_wget -q --timeout=5 -O /dev/null "https://github.com" 2>/dev/null; then
            return 0
        fi
    fi

    return 1
}

# Show manual install instructions when HTTPS download isn't available
show_manual_install_instructions() {
    local platform=$1
    local version=${2:-latest}

    echo ""
    log_error "=========================================="
    log_error "  HTTPS Download Not Available"
    log_error "=========================================="
    echo ""
    log_error "This system cannot download from HTTPS URLs."
    log_error "BusyBox wget (common on embedded devices) doesn't support HTTPS."
    echo ""
    log_info "To install HelixScreen, download the release on another computer"
    log_info "and copy it to this device:"
    printf '\n'
    printf '%b\n' "  1. Download the release:"
    if [ "$version" = "latest" ]; then
        printf '%b\n' "     ${CYAN}https://github.com/${GITHUB_REPO}/releases/latest${NC}"
    else
        printf '%b\n' "     ${CYAN}https://github.com/${GITHUB_REPO}/releases/tag/${version}${NC}"
    fi
    printf '\n'
    printf '%b\n' "  2. Download: ${BOLD}helixscreen-${platform}.zip${NC}"
    printf '\n'
    printf '%b\n' "  3. Copy to this device (note: AD5M needs -O flag):"
    if [ "$platform" = "ad5m" ]; then
        # AD5M /tmp is a tiny tmpfs (~54MB), use /data/ instead
        printf '%b\n' "     ${CYAN}scp -O helixscreen-${platform}.zip root@<this-ip>:/data/${NC}"
        printf '%b\n' "     ${YELLOW}Windows: use WSL, WinSCP (SCP mode), or PuTTY pscp${NC}"
        printf '\n'
        printf '%b\n' "  4. Run the installer with the local file:"
        printf '%b\n' "     ${CYAN}sh /data/install.sh --local /data/helixscreen-${platform}.zip${NC}"
    else
        printf '%b\n' "     ${CYAN}scp helixscreen-${platform}.zip root@<this-ip>:/tmp/${NC}"
        printf '\n'
        printf '%b\n' "  4. Run the installer with the local file:"
        printf '%b\n' "     ${CYAN}sh /tmp/install.sh --local /tmp/helixscreen-${platform}.zip${NC}"
    fi
    printf '\n'
    exit 1
}

# Get latest release version from GitHub (with R2 CDN as primary source)
# Returns the tag name as-is (e.g., "v0.9.3")
# Args: platform (for error message if HTTPS unavailable)
get_latest_version() {
    local platform=${1:-unknown}
    local version=""

    # Try HTTPS sources first (R2 CDN → GitHub API)
    if check_https_capability; then
        # Try R2 manifest first (faster CDN, no API rate limits)
        local manifest_url="${R2_BASE_URL}/${R2_CHANNEL}/manifest.json"
        log_info "Fetching latest version from CDN..."

        _R2_MANIFEST=$(fetch_url "$manifest_url") || true
        _R2_MANIFEST_TRANSPORT="https"
        if [ -n "$_R2_MANIFEST" ]; then
            version=$(echo "$_R2_MANIFEST" | parse_manifest_version)
            if [ -n "$version" ]; then
                # Manifest has bare version (e.g., "0.9.5"), we need the tag (e.g., "v0.9.5")
                version="v${version}"
                log_info "Latest version (CDN): ${version}"
                echo "$version"
                return 0
            fi
            log_warn "CDN manifest found but version could not be parsed, trying GitHub..."
            _R2_MANIFEST=""
            _R2_MANIFEST_TRANSPORT=""
        else
            log_warn "CDN unavailable, trying GitHub..."
        fi

        # Fallback: GitHub API. /releases/latest skips prereleases, so the
        # beta and dev channels list /releases and take the newest non-draft
        # release, prereleases included.
        local url
        if [ "$R2_CHANNEL" != "stable" ]; then
            url="https://api.github.com/repos/${GITHUB_REPO}/releases"
            log_info "Fetching newest ${R2_CHANNEL} version from GitHub..."
            version=$(fetch_url "$url" | parse_newest_release_tag)
        else
            url="https://api.github.com/repos/${GITHUB_REPO}/releases/latest"
            log_info "Fetching latest version from GitHub..."
            version=$(fetch_url "$url" | parse_json_string_field tag_name)
        fi

        if [ -n "$version" ]; then
            echo "$version"
            return 0
        fi
        log_warn "HTTPS sources failed, trying HTTP fallback..."
    else
        log_warn "HTTPS not available, trying HTTP fallback..."
    fi

    # HTTP fallback for systems without SSL (K1, AD5M BusyBox wget)
    local http_manifest_url="${HTTP_BASE_URL}/${R2_CHANNEL}/manifest.json"
    log_info "Fetching latest version via HTTP..."

    _R2_MANIFEST=$(fetch_url_http "$http_manifest_url") || true
    _R2_MANIFEST_TRANSPORT="http"
    if [ -n "$_R2_MANIFEST" ]; then
        version=$(echo "$_R2_MANIFEST" | parse_manifest_version)
        if [ -n "$version" ]; then
            version="v${version}"
            log_info "Latest version (HTTP): ${version}"
            echo "$version"
            return 0
        fi
    fi

    # All sources exhausted — show manual instructions
    log_error "Failed to fetch latest version from any source."
    show_manual_install_instructions "$platform" "latest"
}

# Map a detected platform identifier to the release artifact platform name.
# Most platforms use their own artifact name, but some share artifacts.
# Prints the release platform name to stdout.
get_release_platform() {
    local platform=$1
    local RELEASE_PLATFORM
    case "$platform" in
        snapmaker-u1) RELEASE_PLATFORM="snapmaker-u1" ;;
        *) RELEASE_PLATFORM="$platform" ;;
    esac
    echo "$RELEASE_PLATFORM"
}

# Try to download + validate a single candidate URL.
# Args: url dest transport ("https" | "http") [expected_sha256]
# Returns 0 on success (archive staged at dest), 1 otherwise.
# Validation is format-aware based on dest's filename extension, and is
# followed by the integrity gate in _verify_archive_hash — a gzip/zip CRC only
# proves the bytes arrived intact, not that they are the bytes we published.
_try_download_candidate() {
    local url=$1 dest=$2 transport=$3 expected_sha=${4:-}
    case "$transport" in
        https)
            download_file "$url" "$dest" 300 51200 || return 1 ;;
        http)
            download_file_http "$url" "$dest" 300 || return 1 ;;
        *)
            return 1 ;;
    esac

    case "$dest" in
        *.zip)
            # Not `unzip -t`: BusyBox before 1.32 (K1, AD5M) rejects the option
            # and so every intact zip. _zip_integrity picks a check that works.
            [ "$(_zip_integrity "$dest")" = ok ] || return 1
            ;;
        *)
            gunzip -t "$dest" 2>/dev/null || return 1
            ;;
    esac

    _verify_archive_hash "$dest" "$expected_sha" "$transport" || return 1
    return 0
}

# Normalize to the v-prefixed release tag. Release artifacts live under the
# tag at every transport — R2 dir (releases/vX.Y.Z/), versioned tar filename
# (helixscreen-<plat>-vX.Y.Z.tar.gz), and the GitHub tag (vX.Y.Z). A bare
# version arrives whenever the caller bypasses get_latest_version's own
# normalization: an explicit `--version 0.99.80`, or the in-app updater
# passing the manifest's bare `.version` field. Without the `v` every
# candidate URL 404s. ("local" placeholder for --local installs is untouched.)
# Args: version
_release_tag() {
    case "$1" in
        [0-9]*) echo "v$1" ;;
        *) echo "$1" ;;
    esac
}

# The candidate archive URLs, in the order download_release tries them, and
# the manifest's hashes for them. Fetches the manifest when it is not cached.
# Sets, in the caller's scope (declare them local first): zip_filename
# tar_filename zip_r2 tar_r2 zip_gh tar_gh zip_http tar_http zip_sha tar_sha
# manifest_ok. Releases ship only the zip; the tar.gz candidates reach the
# releases from before that, which shipped both.
# Args: release tag (from _release_tag), release platform (get_release_platform)
_release_candidates() {
    local version=$1 platform=$2 manifest_url

    # NOTE: *_filename are the fixed server-side asset names (fetch URLs). Only
    # the local staged names carry the version.
    zip_filename="helixscreen-${platform}.zip"
    tar_filename="helixscreen-${platform}-${version}.tar.gz"

    # get_latest_version() is invoked as `version=$(get_latest_version ...)`,
    # so the _R2_MANIFEST it caches lives and dies in that command
    # substitution's subshell; without this refetch every download is
    # unverifiable.
    _ensure_manifest "$version" || true

    # The channel manifest only ever describes the LATEST release. Anything it
    # says (asset URLs *and* hashes) is off-limits when the caller pinned an
    # older --version, or we would download the newest build under the old
    # version's name and then fail its hash.
    manifest_ok=false
    manifest_url=""
    if _manifest_covers_version "$version"; then
        manifest_ok=true
        manifest_url=$(echo "$_R2_MANIFEST" | parse_manifest_platform_url "$platform")
    fi
    # A zip-only manifest's url/sha256 describe the zip, not a tarball.
    local manifest_has_tar=true
    case "$manifest_url" in
        "" | *.tar.gz) ;;
        *) manifest_url="" manifest_has_tar=false ;;
    esac

    # Zip gets tried before tar at each HTTPS transport.
    zip_r2="${R2_BASE_URL}/releases/${version}/${zip_filename}"
    tar_r2="${manifest_url:-${R2_BASE_URL}/releases/${version}/${tar_filename}}"
    zip_gh="https://github.com/${GITHUB_REPO}/releases/download/${version}/${zip_filename}"
    tar_gh="https://github.com/${GITHUB_REPO}/releases/download/${version}/${tar_filename}"
    zip_http="${HTTP_BASE_URL}/releases/${version}/${zip_filename}"
    tar_http="${HTTP_BASE_URL}/releases/${version}/${tar_filename}"
    if [ -n "$manifest_url" ]; then
        tar_http=$(echo "$manifest_url" | sed "s|${R2_BASE_URL}|${HTTP_BASE_URL}|")
    fi

    # All three transports serve byte-identical artifacts (one CI job uploads
    # the same files to the GitHub release and to R2, and generates the
    # manifest from them), so one pair of hashes covers every candidate.
    _check_resolved_release "$version" "$manifest_ok"

    zip_sha=""
    tar_sha=""
    if [ "$manifest_ok" = true ]; then
        zip_sha=$(echo "$_R2_MANIFEST" | parse_manifest_platform_sha256 "$platform" zip)
        if [ "$manifest_has_tar" = true ]; then
            tar_sha=$(echo "$_R2_MANIFEST" | parse_manifest_platform_sha256 "$platform")
        fi
    fi
}

# Ask for a URL with a HEAD request; never fetches the body or writes a file.
# Echoes found, missing (an HTTP 404) or unknown (anything else: DNS, timeout,
# TLS, a proxy, a refusal). A wget that does not list --spider (the python
# shim some K2 firmware ships as wget) is not asked at all, and neither is
# python: both read as unknown, leaving download_release as the check.
_url_probe() {
    local code err
    if _has_real_curl; then
        code=$(curl -sIL --connect-timeout 10 --max-time 20 -A "$_INSTALLER_UA" \
            -o /dev/null -w '%{http_code}' "$1" 2>/dev/null) || true
        case "$code" in
            2??) echo found ;;
            404) echo missing ;;
            *) echo unknown ;;
        esac
    elif command -v wget >/dev/null 2>&1 && wget --help 2>&1 | grep -q -- '--spider'; then
        if err=$(helix_wget --spider -O /dev/null -T 10 "$1" 2>&1); then
            echo found
        else
            case "$err" in
                *404*) echo missing ;;
                *) echo unknown ;;
            esac
        fi
    else
        echo unknown
    fi
}

# The read-only half of download_release, for the plan: confirms the archive
# exists and says whether it can be verified, writing nothing. Exits 1 only
# when every candidate answers 404; a probe that cannot tell continues with
# "release not checked" and download_release stays the real check.
# Sets PROBE_SIZE_TEXT. Args: version platform
probe_release() {
    if [ -n "${local_tarball:-}" ]; then
        PROBE_SIZE_TEXT="local file, $(file_size_text "$local_tarball")"
        return 0
    fi
    if [ -n "${package_dir:-}" ]; then
        PROBE_SIZE_TEXT="package next to the installer, $(_tree_size_mb "$package_dir") MB"
        return 0
    fi
    local zip_filename tar_filename zip_r2 tar_r2 zip_gh tar_gh zip_http tar_http
    local zip_sha tar_sha manifest_ok url answer unknown=false
    # The probe only looks: download_release fetches the manifest again and checks its signature.
    _SIGNATURE_DEFERRED=true
    _release_candidates "$(_release_tag "$1")" "$(get_release_platform "$2")"
    _SIGNATURE_DEFERRED=false
    _R2_MANIFEST=""
    _R2_MANIFEST_TRANSPORT=""
    # shellcheck disable=SC2034  # consumed by plan.sh (confirm_point)
    if [ -n "$zip_sha$tar_sha" ]; then
        PROBE_SIZE_TEXT="SHA256 available"
    else
        PROBE_SIZE_TEXT="no SHA256 published"
    fi
    for url in "$zip_r2" "$tar_r2" "$zip_gh" "$tar_gh" "$zip_http" "$tar_http"; do
        answer=$(_url_probe "$url")
        [ "$answer" = found ] && return 0
        [ "$answer" = unknown ] && unknown=true
    done
    if [ "$unknown" = true ]; then
        # shellcheck disable=SC2034  # consumed by plan.sh (confirm_point)
        PROBE_SIZE_TEXT="release not checked"
        return 0
    fi
    log_error "No HelixScreen $1 release for $2."
    print_release_with_platform_hint "$1" "$(get_release_platform "$2")"
    exit 1
}

# The release with a build for a platform, from the channel manifests in
# stable, beta, dev order, so the least experimental one that has it wins.
# A manifest describes only its channel's latest release. Prints the release
# tag, or returns 1 when no manifest that could be read lists the platform.
# Args: release platform, version tag to skip (the one that just failed)
find_release_with_platform() {
    local ch mver
    for ch in stable beta dev; do
        _fetch_channel_manifest "$ch" || continue
        [ -n "$(echo "$_R2_MANIFEST" | parse_manifest_platform_url "$1")" ] || continue
        mver=$(echo "$_R2_MANIFEST" | parse_manifest_version)
        [ -n "$mver" ] || continue
        mver=$(_release_tag "$mver")
        [ "$mver" = "${2:-}" ] && continue
        echo "$mver"
        return 0
    done
    return 1
}

# After "No HelixScreen <v> release for <platform>": the command that installs
# a release that has one, or the --version hint when none can be named. Only
# names it: installing a beta the user did not ask for is their call.
# Args: version tag that failed, release platform
print_release_with_platform_hint() {
    local found flags=""
    [ "${platform:-}" = "x86-desktop" ] && flags="--desktop "
    if found=$(find_release_with_platform "$2" "$1"); then
        log_error "$found has a $2 build. Install it with --version $found:"
        log_error "  curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- ${flags}--version $found"
    else
        log_error "Pick a release that has a $2 build and pass it with --version, for example:"
        log_error "  curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- ${flags}--version vX.Y.Z"
        log_error "Releases: https://github.com/${GITHUB_REPO}/releases"
    fi
}

# Download release archive. Prefers the unversioned .zip (consumed by both this
# installer and Moonraker Update Manager) and falls back to the versioned
# .tar.gz that releases from before the zip-only ones also shipped. Sets
# _ARCHIVE_FORMAT to record which format won. Tries R2 CDN, then GitHub
# Releases, then the plain-HTTP mirror. A host that cannot do HTTPS (BusyBox
# wget on the AD5M) goes straight to the mirror, since every https://
# candidate would fail there.
download_release() {
    local version
    local platform
    version=$(_release_tag "$1")
    platform=$(get_release_platform "$2")

    # Stage downloads under an identifiable local name (helixscreen-<plat>-<ver>.zip);
    # extract_release()/use_local_tarball() read it back via _archive_tmp_path().
    _ARCHIVE_VERSION="$version"
    _ARCHIVE_PLATFORM="$platform"

    mkdir -p "$TMP_DIR"
    CLEANUP_TMP=true

    # *_dest are the local staged paths; keep them in sync with
    # _archive_tmp_path() above.
    local zip_filename tar_filename zip_r2 tar_r2 zip_gh tar_gh zip_http tar_http
    local zip_sha tar_sha manifest_ok
    _release_candidates "$version" "$platform"
    local zip_dest="${TMP_DIR}/helixscreen-${platform}-${version}.zip"
    local tar_dest="${TMP_DIR}/helixscreen-${platform}-${version}.tar.gz"

    if [ "$manifest_ok" = true ]; then
        # A hash fetched over the plain-HTTP mirror travelled the same
        # unauthenticated channel as the archive will, so it proves integrity
        # (truncation, a stale mirror) but not authenticity, unless the manifest's
        # signature verified. Say so rather than letting "SHA256 verified" imply
        # more than it does.
        if [ "${_R2_MANIFEST_TRANSPORT:-}" = "http" ] &&
            [ "${_R2_MANIFEST_SIGNATURE:-}" != "verified" ]; then
            log_warn "Release hashes came from the plain-HTTP mirror: they detect corruption,"
            log_warn "but cannot prove the release is genuine. Prefer an HTTPS-capable system."
        fi
    else
        log_warn "No release manifest for ${version} — SHA256 verification unavailable."
    fi

    log_info "Downloading HelixScreen ${version} for ${platform}..."

    local size https_ok=false
    check_https_capability && https_ok=true

    # The HTTPS candidates: R2 CDN, then GitHub Releases, zip before tar at each.
    _download_release_https() {
        # --- Attempt 1: R2 CDN, zip preferred ---
        log_info "URL: $zip_r2"
        if _try_download_candidate "$zip_r2" "$zip_dest" https "$zip_sha"; then
            _ARCHIVE_FORMAT="zip"
            size=$(ls -lh "$zip_dest" | awk '{print $5}')
            log_success "Downloaded ${zip_filename} (${size}) from CDN"
            return 0
        fi
        rm -f "$zip_dest"
        log_info "URL: $tar_r2"
        if _try_download_candidate "$tar_r2" "$tar_dest" https "$tar_sha"; then
            _ARCHIVE_FORMAT="tar.gz"
            size=$(ls -lh "$tar_dest" | awk '{print $5}')
            log_success "Downloaded ${tar_filename} (${size}) from CDN"
            return 0
        fi
        rm -f "$tar_dest"
        log_warn "CDN download failed, trying GitHub..."

        # --- Attempt 2: GitHub Releases ---
        log_info "URL: $zip_gh"
        if _try_download_candidate "$zip_gh" "$zip_dest" https "$zip_sha"; then
            _ARCHIVE_FORMAT="zip"
            size=$(ls -lh "$zip_dest" | awk '{print $5}')
            log_success "Downloaded ${zip_filename} (${size}) from GitHub"
            return 0
        fi
        rm -f "$zip_dest"
        log_info "URL: $tar_gh"
        if _try_download_candidate "$tar_gh" "$tar_dest" https "$tar_sha"; then
            _ARCHIVE_FORMAT="tar.gz"
            size=$(ls -lh "$tar_dest" | awk '{print $5}')
            log_success "Downloaded ${tar_filename} (${size}) from GitHub"
            return 0
        fi
        rm -f "$tar_dest"
        return 1
    }
    # The plain-HTTP mirror (server/dl-worker), zip before tar.
    _download_release_http() {
        log_info "Trying HTTP fallback..."
        log_info "URL: $zip_http"
        if _try_download_candidate "$zip_http" "$zip_dest" http "$zip_sha"; then
            _ARCHIVE_FORMAT="zip"
            size=$(ls -lh "$zip_dest" | awk '{print $5}')
            log_success "Downloaded ${zip_filename} (${size}) via HTTP"
            return 0
        fi
        rm -f "$zip_dest"
        log_info "URL: $tar_http"
        if _try_download_candidate "$tar_http" "$tar_dest" http "$tar_sha"; then
            _ARCHIVE_FORMAT="tar.gz"
            size=$(ls -lh "$tar_dest" | awk '{print $5}')
            log_success "Downloaded ${tar_filename} (${size}) via HTTP"
            return 0
        fi
        rm -f "$tar_dest"
        return 1
    }

    # A host whose HTTPS probe fails (BusyBox wget on the AD5M) asks the mirror
    # first. The probe tests github.com, so the HTTPS candidates still follow:
    # a host that cannot reach GitHub may still reach the CDN.
    if [ "$https_ok" = true ]; then
        _download_release_https && return 0
        _download_release_http && return 0
    else
        log_warn "HTTPS not available, trying the plain-HTTP mirror first..."
        _download_release_http && return 0
        _download_release_https && return 0
    fi

    log_error "Failed to download release."
    log_error "Tried zip: $zip_r2"
    log_error "Tried zip: $zip_gh"
    log_error "Tried zip: $zip_http"
    log_error "Tried tar: $tar_r2"
    log_error "Tried tar: $tar_gh"
    log_error "Tried tar: $tar_http"
    if [ -n "$_DOWNLOAD_HTTP_CODE" ] && [ "$_DOWNLOAD_HTTP_CODE" != "200" ]; then
        log_error "HTTP status: $_DOWNLOAD_HTTP_CODE"
    fi
    log_error ""
    log_error "Possible causes:"
    log_error "  - Version ${version} may not exist for platform ${platform}"
    log_error "  - Network connectivity issues"
    log_error "  - CDN, GitHub, and HTTP mirror may be unavailable"
    if [ "$_UNVERIFIED_HTTP_REFUSED" = true ]; then
        log_error "  - Every remaining candidate was a plain-HTTP download with no"
        log_error "    published SHA256, which this installer will not extract over"
        log_error "    your install unverified."
    fi
    log_error ""
    log_error "To install manually, download on another machine and use:"
    log_error "  ./install.sh --local /path/to/${zip_filename}"
    if [ "$_UNVERIFIED_HTTP_REFUSED" = true ]; then
        log_error ""
        log_error "Installing the CURRENT release instead usually fixes this — its"
        log_error "manifest carries hashes for every artifact. To accept an"
        log_error "unverified download anyway (not recommended):"
        if _signature_required; then
            log_error "  HELIX_ALLOW_UNSIGNED=1 sh install.sh ..."
        else
            log_error "  HELIX_ALLOW_UNVERIFIED_HTTP=1 sh install.sh ..."
        fi
    fi
    exit 1
}

# Use a local release archive instead of downloading.
# Accepts either .zip (preferred) or .tar.gz (legacy). Format is detected from
# the source filename extension and recorded in _ARCHIVE_FORMAT for
# extract_release() to dispatch on.
use_local_tarball() {
    local src=$1

    log_info "Using local archive: $src"

    case "$src" in
        *.zip)    _ARCHIVE_FORMAT="zip" ;;
        *.tar.gz|*.tgz) _ARCHIVE_FORMAT="tar.gz" ;;
        *)
            log_error "Unrecognized archive extension: $src"
            log_error "Expected a .zip or .tar.gz file."
            exit 1
            ;;
    esac

    validate_archive "$src" "Local "

    # Stage the archive under its canonical TMP_DIR name so extract_release()
    # and the in-app update flow can find it regardless of the source path.
    # Prefer a symlink to avoid copying large files on constrained devices.
    mkdir -p "$TMP_DIR"
    # shellcheck disable=SC2034  # consumed by common.sh error_handler (sibling module)
    CLEANUP_TMP=true

    local dest
    dest=$(_archive_tmp_path)
    # A symlink resolves relative to its own directory, so one made in TMP_DIR
    # to a relative $src would dangle. Resolve first; an empty answer keeps
    # $src as written.
    local abs_src abs_dest
    abs_src=$(host_canonical_path "$src" 2>/dev/null) || abs_src=""
    [ -n "$abs_src" ] || abs_src="$src"
    abs_dest=$(host_canonical_path "$dest" 2>/dev/null) || abs_dest=""
    # The archive may already be the staging file under another spelling;
    # clearing $dest then would delete the user's only copy.
    if [ "$abs_src" != "$abs_dest" ]; then
        # `|| true` on each attempt: under set -e a failed ln or cp must reach the
        # readable check below, which is what decides.
        rm -f "$dest"
        ln -sf "$abs_src" "$dest" 2>/dev/null || true
        if [ ! -r "$dest" ]; then
            # No symlinks (FAT/exFAT), or the link dangles: copy instead.
            rm -f "$dest"
            cp "$abs_src" "$dest" 2>/dev/null || true
        fi
        if [ ! -r "$dest" ]; then
            log_error "Failed to stage archive at $dest"
            log_error "  Source: $abs_src"
            log_error "  Check that the source file exists and the temp directory is writable."
            exit 1
        fi
    fi

    local size
    size=$(ls -lh "$src" | awk '{print $5}')
    log_success "Using local archive (${size}, ${_ARCHIVE_FORMAT})"
}

# Stage an already-extracted package as use_local_tarball stages an archive:
# extract_release copies the tree where it would unpack one, and every check
# after that is the archive's. The tree itself is only read.
use_package_tree() {
    log_info "Using the package at $1"
    _ARCHIVE_FORMAT="tree"
    _ARCHIVE_TREE="$1"
    mkdir -p "$TMP_DIR"
    # shellcheck disable=SC2034  # consumed by common.sh error_handler (sibling module)
    CLEANUP_TMP=true
}

# True when both paths name one directory, symlinks resolved.
_same_dir() {
    [ -n "$1" ] && [ -n "$2" ] || return 1
    [ "$(host_canonical_path "$1")" = "$(host_canonical_path "$2")" ]
}

# The release package this installer was unpacked with: its own directory,
# when that holds the payload extract_release requires and the
# release_info.json the packaging bakes. Looked for only when nothing else
# names what to install (--version, --local, --update, an uninstall, the
# in-app updater), and never at a root an install lives at: the install.sh
# inside an installed tree resolves online, since installing a tree onto
# itself means nothing. settle_package_beside_installer checks INSTALL_DIR
# once it is known.
# Sets package_dir, package_version (a release tag) and package_platform (the
# release platform its asset names); package_dir stays empty otherwise.
detect_package_beside_installer() {
    package_dir=""
    package_version=""
    package_platform=""
    [ -z "${version:-}" ] && [ -z "${local_tarball:-}" ] || return 0
    [ "${update_mode:-false}" != true ] && [ "${uninstall_mode:-false}" != true ] || return 0
    # --first-boot runs the copy of install.sh inside the installed tree.
    [ "${first_boot_mode:-false}" != true ] || return 0
    _is_self_update && return 0

    local dir root asset ver
    dir=$(installer_self_dir) || return 0
    for root in $_HELIX_KNOWN_INSTALL_DIRS ${KLIPPER_HOME:+"$KLIPPER_HOME/helixscreen"} \
        "$(desktop_install_root 2>/dev/null || true)"; do
        _same_dir "$dir" "$root" && return 0
    done
    # The tar layout's top directory. The release zip is flat, so unpacked in
    # place its payload sits among whatever else that directory holds, and
    # copying the directory would install all of it.
    [ "${dir##*/}" = helixscreen ] || return 0
    [ -f "$dir/bin/helix-screen" ] && [ -d "$dir/ui_xml" ] && [ -d "$dir/assets" ] || return 0
    [ -f "$dir/release_info.json" ] || return 0
    asset=$(parse_json_string_field asset_name < "$dir/release_info.json")
    ver=$(parse_json_string_field version < "$dir/release_info.json")
    case "$asset" in
        helixscreen-?*.zip) ;;
        *) return 0 ;;
    esac
    [ -n "$ver" ] || return 0

    package_dir="$dir"
    # shellcheck disable=SC2034  # consumed by main.sh (main)
    package_version=$(_release_tag "$ver")
    package_platform="${asset#helixscreen-}"
    package_platform="${package_platform%.zip}"
}

# Once INSTALL_DIR is known: forget a package that is the install itself, and
# refuse one built for another platform before anything is checked or
# changed. A package's platform is the release asset it names, the one this
# host's self-update would fetch.
settle_package_beside_installer() {
    [ -n "${package_dir:-}" ] || return 0
    if _same_dir "$package_dir" "${INSTALL_DIR:-}"; then
        package_dir=""
        return 0
    fi
    local want
    want=$(helix_self_update_asset "$platform")
    want="${want#helixscreen-}"
    want="${want%.zip}"
    [ "$package_platform" = "$want" ] && return 0

    log_error "This package is for ${package_platform}, but this computer needs ${want}."
    case "$package_platform" in
        x86-desktop) [ "$want" = x86 ] && log_error "To install it as a window on this desktop, add --desktop." ;;
        x86) [ "$want" = x86-desktop ] && log_error "To install it as a kiosk that takes over the screen, add --kiosk." ;;
    esac
    log_error "Or download helixscreen-${want} from https://github.com/${GITHUB_REPO}/releases"
    log_error "Nothing changed."
    exit 1
}

# The first 20 bytes of @1 as space-separated hex ("7f 45 4c 46 02 ..."), or
# whatever the first working hex reader printed when the file is not an ELF;
# nothing when no reader could read it.
read_elf_header() {
    local binary=$1
    # Read first 20 bytes of ELF header as space-separated hex.
    #
    # Each tool reads the file directly. Piping through `dd` made all three
    # attempts share a single producer, so one broken `dd` defeated the whole
    # fallback chain: a Pi CM4 with 32-bit userspace under a 64-bit kernel
    # segfaults in `dd bs=1` via the libarmmem memcpy shim that Raspberry Pi OS
    # force-loads from /etc/ld.so.preload.
    #
    # Order is load-bearing, verified against the physical fleet:
    #   hexdump - the only capable tool on minimal BusyBox (Elegoo CC1, where
    #             the `od` applet lacks -A/-t/-N and `xxd` is absent)
    #   od      - covers hosts with no hexdump at all (BTT CB1)
    #   xxd     - last; missing from several embedded images
    #
    # Each candidate must start with the ELF magic to be accepted, so a tool
    # that emits address offsets or a usage banner falls through to the next
    # method rather than being misread as a corrupt binary.
    local header="" raw="" candidate=""

    _try_header() {
        [ -n "$header" ] && return 0
        [ -z "$candidate" ] && return 1
        [ -z "$raw" ] && raw=$candidate
        case "$candidate" in
            "7f 45 4c 46 "*) header=$candidate ;;
        esac
        [ -n "$header" ]
    }

    candidate=$(hexdump -v -n 20 -e '1/1 "%02x "' "$binary" 2>/dev/null) || true
    _try_header || true
    if [ -z "$header" ]; then
        candidate=$(od -A n -t x1 -v -N 20 "$binary" 2>/dev/null | tr '\n' ' ' | tr -s ' ' | sed 's/^ //;s/ $//') || true
        _try_header || true
    fi
    if [ -z "$header" ]; then
        candidate=$(xxd -p -l 20 "$binary" 2>/dev/null | sed 's/../& /g;s/ $//') || true
        _try_header || true
    fi

    # Safety net: the original dd-piped forms. Retained so any platform whose
    # tools reject the direct-read flags behaves exactly as it did before.
    if [ -z "$header" ]; then
        candidate=$(dd if="$binary" bs=1 count=20 2>/dev/null | hexdump -v -e '1/1 "%02x "' 2>/dev/null) || true
        _try_header || true
    fi
    if [ -z "$header" ]; then
        candidate=$(dd if="$binary" bs=1 count=20 2>/dev/null | od -A n -t x1 -v 2>/dev/null | tr '\n' ' ' | tr -s ' ' | sed 's/^ //;s/ $//') || true
        _try_header || true
    fi
    if [ -z "$header" ]; then
        candidate=$(dd if="$binary" bs=1 count=20 2>/dev/null | xxd -p 2>/dev/null | sed 's/../& /g;s/ $//') || true
        _try_header || true
    fi

    # A file that read fine but isn't an ELF still needs the "not an ELF"
    # diagnosis below, not "cannot read".
    if [ -z "$header" ] && [ -n "$raw" ]; then
        header=$raw
    fi

    printf '%s\n' "$header"
}

# Writes member @2 of release archive @1 to stdout: a .zip is flat, a .tar.gz
# keeps its payload under a helixscreen/ top directory. Fails, writing
# nothing useful, when the archive or member cannot be read.
_archive_member() {
    case "$1" in
        *.zip)
            if command -v unzip >/dev/null 2>&1; then
                unzip -p "$1" "$2"
            else
                python3 -c 'import sys, zipfile; sys.stdout.buffer.write(zipfile.ZipFile(sys.argv[1]).read(sys.argv[2]))' "$1" "$2"
            fi
            ;;
        *) gunzip -c "$1" | tar xOf - "helixscreen/$2" ;;
    esac
}

# The Pi build a release archive is, from the release_info.json it carries:
# helixscreen-pi.zip names pi and helixscreen-pi32.zip names pi32. Every other
# build (k2, snapmaker-u1, ad5m, cc1, ...) needs a firmware layout only
# detection can find, so its archive names nothing. The archive's binary must
# agree (64-bit ARM for pi, 32-bit ARM for pi32), or it names nothing. Never
# fails, even under set -eu: an archive or member it cannot read names nothing.
# Reads only, writing nothing.
# Args: archive (.zip, or .tar.gz)
package_build_platform() {
    local archive=$1 info asset key want header
    [ -f "$archive" ] || return 0
    info=$(_archive_member "$archive" release_info.json 2>/dev/null) || info=""
    asset=$(printf '%s\n' "$info" | parse_json_string_field asset_name) || asset=""
    case "$asset" in
        helixscreen-pi.zip) key=pi want=7f454c46:02:b7 ;;
        helixscreen-pi32.zip) key=pi32 want=7f454c46:01:28 ;;
        *) return 0 ;;
    esac
    # Straight off the stream: this runs before the confirm point, which promises
    # nothing has been written yet, so there is no temp file to hold the header.
    header=$(_archive_member "$archive" bin/helix-screen 2>/dev/null | head -c 20 |
        od -A n -t x1 -v 2>/dev/null | tr '\n' ' ' | tr -s ' ' | sed 's/^ //;s/ $//') || header=""
    if [ -z "$header" ]; then
        header=$(_archive_member "$archive" bin/helix-screen 2>/dev/null | head -c 20 |
            hexdump -v -e '1/1 "%02x "' 2>/dev/null) || header=""
    fi
    [ "$(printf '%s\n' "$header" | awk '{print $1 $2 $3 $4 ":" $5 ":" $19}')" = "$want" ] || return 0
    echo "$key"
}


# Validate binary architecture matches the current system
# Args: binary_path platform
# Returns: 0 if valid, 1 if mismatch or error
validate_binary_architecture() {
    local binary=$1
    local platform=$2

    if [ ! -f "$binary" ]; then
        log_error "Binary not found: $binary"
        return 1
    fi

    local header
    header=$(read_elf_header "$binary") || header=""

    if [ -z "$header" ]; then
        log_error "Cannot read binary header (no working hex reader, or file is empty)"
        log_error "  Tried: hexdump, od, xxd (direct and via dd)"
        return 1
    fi

    # Parse space-separated hex bytes into individual values
    # Header format: "7f 45 4c 46 CC ... XX XX MM MM ..."
    # Byte 0-3: ELF magic (7f 45 4c 46)
    # Byte 4: EI_CLASS (01=32-bit, 02=64-bit)
    # Byte 18-19: e_machine LE (28 00=ARM, b7 00=AARCH64)

    local magic
    magic=$(echo "$header" | awk '{printf "%s%s%s%s", $1, $2, $3, $4}')
    if [ "$magic" != "7f454c46" ]; then
        log_error "Binary is not a valid ELF file"
        return 1
    fi

    local elf_class
    elf_class=$(echo "$header" | awk '{print $5}')

    local machine_lo
    machine_lo=$(echo "$header" | awk '{print $19}')

    # Determine expected values based on platform
    local expected_class expected_machine_lo expected_desc
    case "$platform" in
        ad5m|cc1|k2|pi32)
            expected_class="01"
            expected_machine_lo="28"
            expected_desc="ARM 32-bit (armv7l)"
            ;;
        ad5x|k1)
            expected_class="01"
            expected_machine_lo="08"
            expected_desc="MIPS 32-bit (mipsel)"
            ;;
        pi|snapmaker-u1)
            expected_class="02"
            expected_machine_lo="b7"
            expected_desc="AARCH64 64-bit"
            ;;
        x86|x86-desktop)
            expected_class="02"
            expected_machine_lo="3e"
            expected_desc="x86_64 64-bit"
            ;;
        *)
            log_warn "Unknown platform '$platform', skipping architecture validation"
            return 0
            ;;
    esac

    local actual_desc
    if [ "$elf_class" = "01" ] && [ "$machine_lo" = "28" ]; then
        actual_desc="ARM 32-bit (armv7l)"
    elif [ "$elf_class" = "01" ] && [ "$machine_lo" = "08" ]; then
        actual_desc="MIPS 32-bit (mipsel)"
    elif [ "$elf_class" = "02" ] && [ "$machine_lo" = "b7" ]; then
        actual_desc="AARCH64 64-bit"
    elif [ "$elf_class" = "02" ] && [ "$machine_lo" = "3e" ]; then
        actual_desc="x86_64 64-bit"
    else
        actual_desc="unknown (class=$elf_class, machine=$machine_lo)"
    fi

    if [ "$elf_class" != "$expected_class" ] || [ "$machine_lo" != "$expected_machine_lo" ]; then
        log_error "Architecture mismatch!"
        log_error "  Expected: $expected_desc (for platform '$platform')"
        log_error "  Got:      $actual_desc"
        log_error "  This binary was built for the wrong platform."
        return 1
    fi

    log_info "Architecture validated: $actual_desc"
    return 0
}

# Find a writable, persistent mount dir on a DIFFERENT filesystem than
# INSTALL_PARENT with room for an off-partition rollback backup.
#
# Used when the install partition is too tight to hold the old + new install
# at once (e.g. K2 /opt: ~240MB, ~81MB free). Relocating the old install to a
# roomy partition frees the install fs so the new tree can move in, and the
# off-partition copy serves as the rollback source on failure. Free space and
# filesystem identity come from _fs_free_mb / _fs_id in common.sh.

# Echo the size of a directory tree in MB.
#
# Echoes NOTHING when the measurement fails. Callers must treat that as
# "unknown" and refuse to proceed — never as zero. A zero silently turns every
# space guard below into `free < 10`, which passes on any healthy filesystem
# and protects nothing; that is the failure mode where the install dies
# mid-copy with ENOSPC having reported no problem at all.
# Verified present on BusyBox 1.29.3 (AD5M) and 1.33.2 (K2).
#
# Reports the larger of the allocated and the apparent size. The copy this
# sizes lands on another filesystem, where the tree takes at least its byte
# length, while allocation on the source can read far lower: ZFS counts a file
# written seconds ago as one block until its transaction group commits, and a
# compressing filesystem stores runs of zeros in almost nothing. GNU du
# measures apparent size with --apparent-size; BusyBox du has no such option,
# so there the allocated figure stands alone.
_tree_size_mb() {
    local allocated apparent
    allocated=$(du -ms "$1" 2>/dev/null | awk '{print $1}')
    [ -n "$allocated" ] || return 0
    apparent=$(du -ms --apparent-size "$1" 2>/dev/null | awk '{print $1}')
    case "$apparent" in
        '' | *[!0-9]*) apparent=0 ;;
    esac
    if [ "$apparent" -gt "$allocated" ]; then
        echo "$apparent"
    else
        echo "$allocated"
    fi
}

# Whether moving SRC into DST_PARENT is a rename, which needs no free space.
# An unreadable identity answers no, so the caller asks for room to copy.
_swap_is_rename() {
    local src_fs dst_fs
    src_fs=$(_fs_id "$1")
    dst_fs=$(_fs_id "$2")
    [ -n "$src_fs" ] && [ "$src_fs" = "$dst_fs" ]
}

# Decide whether the install swap can actually be performed.
#
# Args: SRC (the extracted tree) DST_PARENT (INSTALL_DIR's parent)
# Returns 0 to proceed, 1 to refuse. Logs the reason either way.
#
# A mv within one filesystem is a rename and needs no free space; across
# filesystems it is a copy-then-delete needing the whole tree's worth. The
# staging dir is routinely on a different partition now (the K2 stages on
# /mnt/UDISK and installs to /opt, because /opt is a 240MB overlay).
#
# The Phase 4 sizing upstream is not a substitute: it measures BEFORE the old
# install is moved aside, and its tight path then relocates that old install
# off-partition on the assumption the freed space suffices — which is false
# whenever the new tree is materially larger than the old one. This runs after
# all of that, against real free space, so an impossible copy fails having
# written nothing rather than dying half-way through with ENOSPC.
_check_swap_space() {
    local src="$1" dst_parent="$2"
    local need_mb free_mb

    _swap_is_rename "$src" "$dst_parent" && return 0

    need_mb=$(_tree_size_mb "$src")
    free_mb=$(_fs_free_mb "$dst_parent")

    # Both values must be plain digits before they reach `$(( ))`.
    #
    # This is not defensive padding. The installer runs under `set -eu`, and
    # dash aborts on `$(( garbage + 10 ))` with "Illegal number" — which would
    # kill the run in the one window where the old install has already been
    # moved aside and the new one is not in place yet, i.e. leave the printer
    # with no install at all. An empty value is just as bad the other way:
    # `$(( "" + 10 ))` quietly evaluates to 10, so the guard degrades to
    # `free < 10` and stops protecting anything.
    case "${need_mb}" in ''|*[!0-9]*) need_mb='' ;; esac
    case "${free_mb}" in ''|*[!0-9]*) free_mb='' ;; esac

    # Unmeasurable is NOT the same as fine. Say so out loud and continue rather
    # than inventing a zero, which would silence the guard on every platform.
    if [ -z "$need_mb" ] || [ -z "$free_mb" ]; then
        log_warn "Could not measure free space for the cross-filesystem install swap; proceeding without the check."
        return 0
    fi

    if [ "$free_mb" -lt $(( need_mb + 10 )) ]; then
        log_error "Not enough space to install: the new tree is ${need_mb}MB but only ${free_mb}MB is free on ${dst_parent}."
        log_error "The staging directory is on a different filesystem, so this step must COPY the tree, not rename it."
        log_error "Free up space on ${dst_parent} and re-run the installer."
        return 1
    fi

    log_info "Cross-filesystem install swap: ${need_mb}MB to copy, ${free_mb}MB free on ${dst_parent}"
    return 0
}

# Put the previous installation back after the swap could not be completed.
#
# Shared by every abort between "old install moved aside" and "new install in
# place": at that point INSTALL_DIR does not exist, so bailing without this
# leaves the box with no install at all. Args: REASON (logged only).
_restore_install_backup() {
    local reason="${1:-unknown}"

    [ -d "${INSTALL_BACKUP:-}" ] || return 0

    log_warn "Rolling back to previous installation (${reason})..."
    # Remove partial new install that may block the rollback mv.
    # Unescalated first, then escalate — the same two-attempt idiom the
    # stale-backup removals use. A forced $SUDO is not the safe choice here:
    # under NoNewPrivileges (self-update) sudo cannot run at all, so escalating
    # first turns a rollback that would have worked on a user-owned parent into
    # a failed one, and a failed rollback leaves the box with no install.
    if [ -d "${INSTALL_DIR}" ]; then
        $(path_sudo "${INSTALL_DIR}") rm -rf "${INSTALL_DIR}" 2>/dev/null || \
            $SUDO rm -rf "${INSTALL_DIR}" 2>/dev/null || true
    fi
    if $(path_sudo "$INSTALL_BACKUP") mv "$INSTALL_BACKUP" "${INSTALL_DIR}" 2>/dev/null || \
       $SUDO mv "$INSTALL_BACKUP" "${INSTALL_DIR}"; then
        log_warn "Rollback complete. Previous installation restored."
        # Off-partition rollback: the cross-fs mv leaves an empty
        # helixscreen-rollback/ dir behind.
        if [ -n "${HELIX_OFFSITE_ROLLBACK_DIR:-}" ]; then
            _remove_offsite_rollback_dir "$HELIX_OFFSITE_ROLLBACK_DIR"
        fi
        return 0
    fi

    log_error "CRITICAL: Rollback failed! Previous install at $INSTALL_BACKUP"
    log_error "Manually restore with: mv $INSTALL_BACKUP ${INSTALL_DIR}"
    return 1
}

# Args: NEEDED_MB INSTALL_PARENT
# Echoes a qualifying candidate dir and returns 0, or echoes nothing and
# returns 1 if none qualifies. Requires NEEDED_MB + 20 MB free on the candidate.
detect_rollback_dir() {
    local needed_mb=$1 install_parent=$2
    local _candidates _cand _dev _free _install_dev

    # Candidate mounts, overridable for testability.
    _candidates="${HELIX_ROLLBACK_CANDIDATES:-$HELIX_ROLLBACK_CANDIDATES_DEFAULT}"

    # Filesystem device backing the install partition — candidates on the same
    # device free no space when we relocate there.
    _install_dev=$(_fs_device "$install_parent")

    for _cand in $_candidates; do
        [ -d "$_cand" ] || continue

        # Must be writable (honor sudo fallback like elsewhere in this file).
        if touch "$_cand/.helix_rollback_test" 2>/dev/null; then
            rm -f "$_cand/.helix_rollback_test" 2>/dev/null
        elif $SUDO touch "$_cand/.helix_rollback_test" 2>/dev/null; then
            $SUDO rm -f "$_cand/.helix_rollback_test" 2>/dev/null
        else
            continue
        fi

        _dev=$(_fs_device "$_cand")
        # Skip tmpfs — volatile RAM, a reboot mid-update loses the rollback.
        [ "$_dev" = "tmpfs" ] && continue
        # Skip same filesystem as the install — relocating there frees nothing.
        [ "$_dev" = "$_install_dev" ] && continue

        _free=$(_fs_free_mb "$_cand")
        if [ -n "$_free" ] && [ "$_free" -ge $(( needed_mb + 20 )) ]; then
            echo "$_cand"
            return 0
        fi
    done

    return 1
}

# A ${INSTALL_DIR}.old.<seconds> name nothing holds yet.
_free_timestamped_install_backup_name() {
    local _ftibn_n
    _ftibn_n="$(date +%s)"
    while [ -e "${INSTALL_DIR}.old.${_ftibn_n}" ]; do
        _ftibn_n=$((_ftibn_n + 1))
    done
    echo "${INSTALL_DIR}.old.${_ftibn_n}"
}

# Roomy-partition half of the update swap: pick the backup name, clear a stale
# one, and mv the old install aside so the new tree can take its place.
# One caller — extract_release()'s same-filesystem swap branch. The mod-owned
# guard runs first: an INSTALL_DIR under the firmware mod's tree is the mod's
# payload root, and moving it aside (then rm -rf'ing the .old on the NEXT
# update) is exactly the destructive step --mod-payload exists to replace.
# Sets INSTALL_BACKUP on success; returns 1 when the mv fails.
backup_install_dir_for_update() {
    host_refuse_mod_owned "update backup" "$INSTALL_DIR"

    # Prefer INSTALL_DIR.old. A stale one holding settings the live install
    # lacks may be the only copy of them, so it moves to a timestamped name.
    # One that can't be removed (e.g. root-owned under NoNewPrivileges) stays,
    # and this run's backup takes a timestamped name so the swap succeeds.
    INSTALL_BACKUP="${INSTALL_DIR}.old"
    if [ -d "$INSTALL_BACKUP" ] && install_tree_holds_settings_beyond "$INSTALL_BACKUP" "$INSTALL_DIR"; then
        local _bidu_aside
        _bidu_aside="$(_free_timestamped_install_backup_name)"
        if mv "$INSTALL_BACKUP" "$_bidu_aside" 2>/dev/null || $SUDO mv "$INSTALL_BACKUP" "$_bidu_aside" 2>/dev/null; then
            _warn_kept_settings_tree "Moved aside to" "$_bidu_aside"
        fi
    fi
    if [ -d "$INSTALL_BACKUP" ]; then
        if install_tree_holds_settings_beyond "$INSTALL_BACKUP" "$INSTALL_DIR"; then
            INSTALL_BACKUP="$(_free_timestamped_install_backup_name)"
            log_warn "Could not move aside ${INSTALL_DIR}.old, which holds its own settings; using $INSTALL_BACKUP instead"
        else
            log_info "Removing stale backup from previous install..."
            if ! rm -rf "$INSTALL_BACKUP" 2>/dev/null && ! $SUDO rm -rf "$INSTALL_BACKUP" 2>/dev/null; then
                INSTALL_BACKUP="$(_free_timestamped_install_backup_name)"
                log_warn "Could not remove stale .old dir (root-owned?); using $INSTALL_BACKUP instead"
            fi
        fi
    fi

    # Atomic swap: move old install to backup
    if ! $(path_sudo "${INSTALL_DIR}") mv "${INSTALL_DIR}" "$INSTALL_BACKUP"; then
        return 1
    fi
    return 0
}

# Payload-root env preservation (mod hosts): keep an operator-authored
# config/helixscreen.env byte-identical across a payload update by renaming
# the incoming archive's copy to helixscreen.env.new inside the staged tree,
# before any swap or in-place merge can land it on top of the live file.
#
# The env on a mod host is the rig's own runtime configuration
# (HELIX_CONFIG_DIR, log routing the mod's bootstrap reads); silently swapping
# in the bundled default would reroute the install, and the generic
# backup/restore round-trip is not byte-stable — extract_release's one-time
# LOG_LEVEL migration rewrites the restored file. The .new copy keeps new
# template keys visible to the operator without touching the live file.
#
# Sets PAYLOAD_ENV_PRESERVED=1 when it renamed the incoming copy; extract_release
# reads that to skip the env migration. Always returns 0 — a payload with no
# existing env, or an archive shipping none, is not an error.
preserve_payload_env() {
    local new_root="$1" dest_root="$2"
    [ -f "${dest_root}/config/helixscreen.env" ] || return 0
    [ -f "${new_root}/config/helixscreen.env" ] || return 0
    if mv "${new_root}/config/helixscreen.env" \
          "${new_root}/config/helixscreen.env.new"; then
        PAYLOAD_ENV_PRESERVED=1
        log_info "Preserved existing helixscreen.env (incoming copy kept as helixscreen.env.new)"
    else
        log_warn "Could not set the incoming helixscreen.env aside; restoring the existing one from backup instead"
    fi
    return 0
}

# --mod-payload's in-place content replacement.
#
# The payload root itself is never moved or removed: inside the mod's tree it
# is untracked-but-theirs (their OTA and their bootstrap both know the path),
# and under --mod-payload-root it is the operator's chosen root. Only the
# root's CHILDREN are replaced, and config/ and platform/ survive wholesale -
# config/ holds the operator's runtime configuration (preserve_payload_env's
# byte-identical contract) and platform/ holds the deployed hooks the mod's
# launcher sources; both are re-merged, never swapped.
#
# Args: NEW_ROOT (the extracted tree) DEST_ROOT (the live payload root).
# Returns 0 on success; 1 aborts the install (the caller exits).
payload_replace_contents() {
    local new_root="$1" dest_root="$2"
    local item base

    mkdir -p "$dest_root"

    # Out with the old payload's children, config/ and platform/ excepted.
    # A failed rm must abort: mv below cannot overwrite a non-empty dir.
    for item in "$dest_root"/* "$dest_root"/.*; do
        [ -e "$item" ] || continue
        base=$(basename "$item")
        case "$base" in
            .|..|config|platform) continue ;;
        esac
        if ! rm -rf "$item"; then
            log_error "Failed to remove old payload entry: $base"
            return 1
        fi
    done

    # In with the new, same two exceptions.
    for item in "$new_root"/* "$new_root"/.*; do
        [ -e "$item" ] || continue
        base=$(basename "$item")
        case "$base" in
            .|..|config|platform) continue ;;
        esac
        if ! mv "$item" "$dest_root/$base"; then
            log_error "Failed to install payload entry: $base"
            return 1
        fi
    done

    # Merge the incoming config/ without overwriting operator files: entries
    # the payload does not already have land, and directories present on both
    # sides merge at file level. A file the release ships and owns (the init
    # script the service is installed from, the helper scripts) is replaced,
    # or an updated payload would keep installing the first one it received.
    if [ -d "$new_root/config" ]; then
        local subitem subbase
        mkdir -p "$dest_root/config"
        for item in "$new_root/config"/*; do
            [ -e "$item" ] || continue
            base=$(basename "$item")
            if [ -f "$item" ] && [ -f "$dest_root/config/$base" ] \
                && ! helix_is_user_config_name "$base"; then
                if mv -f "$item" "$dest_root/config/$base" 2>/dev/null; then
                    log_info "Updated shipped payload config: $base"
                fi
            elif [ ! -e "$dest_root/config/$base" ]; then
                mv "$item" "$dest_root/config/$base" 2>/dev/null || true
                log_info "Added new payload config default: $base"
            elif [ -d "$item" ] && [ -d "$dest_root/config/$base" ]; then
                for subitem in "$item"/*; do
                    [ -e "$subitem" ] || continue
                    subbase=$(basename "$subitem")
                    if [ ! -e "$dest_root/config/$base/$subbase" ]; then
                        mv "$subitem" "$dest_root/config/$base/$subbase" 2>/dev/null || true
                    fi
                done
            fi
        done
    fi
    return 0
}

# HELIX_UPDATE_KEEP_PREVIOUS=1 (set by the app's automatic install, #1304):
# the previous install must survive this update, intact and beside the new
# one, so the launcher can put it back if the new version never comes up
# healthy. Only the same-filesystem swap leaves such a copy; every other
# update shape (in place, payload, off-partition) is refused before it
# touches the existing install.
_keep_previous_requested() {
    [ "${HELIX_UPDATE_KEEP_PREVIOUS:-}" = "1" ]
}

# _refuse_without_kept_copy WHY EXTRACT_DIR: stop an update that cannot keep
# the previous install.
_refuse_without_kept_copy() {
    log_error "This update cannot keep the previous version to roll back to ($1); nothing was changed."
    log_error "Install it from Settings > Updates instead."
    cd / 2>/dev/null || true
    rm -rf "$2"
    exit 1
}

# Put the board's own preset in place of the packaged one, on a first install.
# One cc1 package serves both Centauri Carbons and is baked with the first one's
# preset, whose white balance corrects that printer's panel only. COSMOS names the
# Centauri Carbon 2 in its device tree. HELIX_DT_MODEL redirects the probe in tests.
# Args: $1 = platform
select_board_preset() {
    [ "$1" = cc1 ] || return 0
    grep -q "Centauri Carbon 2" "${HELIX_DT_MODEL:-/proc/device-tree/model}" 2>/dev/null || return 0
    local preset="${INSTALL_DIR}/assets/config/presets/cc2.json"
    if [ -f "$preset" ] && $(file_sudo "${INSTALL_DIR}/config") cp "$preset" "${INSTALL_DIR}/config/settings.json"; then
        log_info "Centauri Carbon 2 detected: using its own defaults"
    else
        log_warn "Could not apply the Centauri Carbon 2 defaults; colors may look wrong until setup finishes"
    fi
}

# Extract archive with atomic swap and rollback protection.
# Dispatches on _ARCHIVE_FORMAT for zip vs tar.gz. Expects the archive already
# staged at _archive_tmp_path() by download_release() or use_local_tarball().
extract_release() {
    local platform=$1
    local archive
    archive=$(_archive_tmp_path)
    local extract_dir="${TMP_DIR}/extract"
    local new_install="${extract_dir}/helixscreen"

    # Pre-flight: check TMP_DIR has enough space for extraction.
    # Releases unpack to at most 1.92x their archive (block rounding included),
    # so require twice the archive + margin. The app's download check asks for
    # the same (kInstallerExtractFactor in update_checker.cpp).
    local archive_mb extract_required_mb tmp_available_mb
    if [ "${_ARCHIVE_FORMAT:-}" = tree ]; then
        # Already extracted: the copy needs the tree's own size.
        archive_mb=$(_tree_size_mb "$archive")
        case "$archive_mb" in
            '' | *[!0-9]*)
                log_error "Could not measure the package at $archive; nothing was copied."
                exit 1
                ;;
        esac
        extract_required_mb=$(( archive_mb + 20 ))
    else
        # Byte length, rounded up: allocated blocks (du) undercount a file
        # that was just downloaded onto ZFS.
        archive_mb=$(wc -c < "$archive" 2>/dev/null | awk '{print int(($1 + 1048575) / 1048576)}')
        [ -z "$archive_mb" ] && archive_mb=$(ls -l "$archive" | awk '{print int($5/1048576)}')
        extract_required_mb=$(( (archive_mb * 2) + 20 ))
    fi

    local tmp_check_dir
    tmp_check_dir=$(dirname "$TMP_DIR")
    while [ ! -d "$tmp_check_dir" ] && [ "$tmp_check_dir" != "/" ]; do
        tmp_check_dir=$(dirname "$tmp_check_dir")
    done
    tmp_available_mb=$(_fs_free_mb "$tmp_check_dir")

    if [ -n "$tmp_available_mb" ] && [ "$tmp_available_mb" -lt "$extract_required_mb" ]; then
        # The app shows only the first error line, so it carries the numbers.
        log_error "Not enough space to unpack the update: $tmp_check_dir has ${tmp_available_mb}MB free, needs ${extract_required_mb}MB."
        log_error "Try: TMP_DIR=/path/with/space sh install.sh ..."
        exit 1
    fi

    log_info "Extracting release (${_ARCHIVE_FORMAT})..."

    # Phase 1: Extract to temporary directory
    mkdir -p "$extract_dir"
    cd "$extract_dir" || exit 1

    local extract_ok=false
    case "${_ARCHIVE_FORMAT:-tar.gz}" in
        tree)
            # A copy, never a move: the tree is the user's extracted package.
            # -R without -p: the copy belongs to whoever runs the install, as
            # the tar path's -o does, and symlinks stay symlinks (BusyBox too).
            cp -R "$archive" "${extract_dir}/helixscreen" && extract_ok=true
            ;;
        zip)
            # The zip has a FLAT layout (no top-level helixscreen/ dir). That's
            # the contract with Moonraker Update Manager — it extracts straight
            # into the printer_data helixscreen directory. To keep downstream
            # code layout-agnostic, we re-create the helixscreen/ prefix here
            # by extracting into a subdirectory.
            # -o overwrites without prompting (no TTY in CI / systemd contexts),
            # -q suppresses the per-file listing. Fall back to python zipfile
            # when unzip isn't present (recent Creality K2 firmware).
            mkdir -p helixscreen
            if command -v unzip >/dev/null 2>&1; then
                ( cd helixscreen && unzip -q -o "$archive" ) && extract_ok=true
            elif _has_python; then
                _py_unzip_extract "$archive" "${extract_dir}/helixscreen" && extract_ok=true
            fi
            ;;
        *)
            # `-o` means "don't restore user:group". Without it a root extract
            # restores the numeric uid/gid the archive was built with (1001 on
            # the CI runner), leaving the install owned by a user that does not
            # exist on the printer. It is needed here as well as at packaging
            # time because archives already published still carry those ids.
            #
            # `-o` is the ONLY portable spelling: BusyBox tar (1.33.2 on the K2)
            # documents `-o` but has no --no-same-owner long option, so passing
            # the long form fails extraction outright on every Creality box.
            # GNU tar accepts -o as an alias for --no-same-owner when extracting.
            #
            # BusyBox tar doesn't support -z; use gunzip pipe on embedded platforms
            case "$platform" in
                ad5m|ad5x|k1|k2)
                    gunzip -c "$archive" | tar xof - && extract_ok=true ;;
                *)
                    tar -xzof "$archive" && extract_ok=true ;;
            esac
            ;;
    esac

    if [ "$extract_ok" = false ]; then
        local post_mb
        post_mb=$(_fs_free_mb "$tmp_check_dir")
        if [ -n "$post_mb" ] && [ "$post_mb" -lt 5 ]; then
            log_error "Failed to extract archive: no space left on device."
            log_error "Filesystem $(_fs_id "$tmp_check_dir") is full."
            log_error "Try: TMP_DIR=/path/with/space sh install.sh ..."
        else
            log_error "Failed to extract archive."
            log_error "The archive may be corrupted. Try re-downloading."
        fi
        rm -rf "$extract_dir"
        exit 1
    fi

    # Phase 2: Validate extracted content.
    #
    # The in-place update path (NoNewPrivileges, parent read-only) deletes the
    # old contents before moving the new ones in — so a new tree missing any
    # critical top-level entry leaves the user with a half-installed system
    # (see prestonbrown/helixscreen#970: ui_xml absent → "Could not find
    # HelixScreen data root" dead loop). Validate the full set up-front so we
    # bail BEFORE touching the existing install.
    _missing=""
    for _required in bin/helix-screen ui_xml assets; do
        if [ ! -e "${new_install}/${_required}" ]; then
            _missing="${_missing} ${_required}"
        fi
    done
    if [ -n "$_missing" ]; then
        log_error "Extracted archive is incomplete — missing:${_missing}"
        log_error "Expected layout: helixscreen/{bin/helix-screen, ui_xml/, assets/, …}"
        log_error "The archive may be corrupted or built without all asset stages."
        log_error "Existing installation is untouched."
        rm -rf "$extract_dir"
        exit 1
    fi

    # Phase 3: Validate architecture
    if ! validate_binary_architecture "${new_install}/bin/helix-screen" "$platform"; then
        log_error "Aborting installation due to architecture mismatch."
        rm -rf "$extract_dir"
        exit 1
    fi

    # The desktop flavour is recognised, updated and uninstalled by the
    # release_info.json its payload ships, so an archive that is not the
    # desktop build (a kiosk x86 zip handed to --local) must not land there.
    if [ "$platform" = "x86-desktop" ] && ! desktop_payload_is_ours "$new_install"; then
        log_error "This archive is not the x86 desktop build: its release_info.json does not"
        log_error "name $(helix_self_update_asset x86-desktop). Existing installation is untouched."
        rm -rf "$extract_dir"
        exit 1
    fi

    # Payload roots (mod-managed hosts) preserve an existing env file exactly:
    # the incoming copy is set aside as .new here, before any Phase 4 swap or
    # in-place merge can land it on top of the operator's file.
    PAYLOAD_ENV_PRESERVED=0
    if [ "${HOST_SERVICE_MECHANISM:-}" = "mod-managed" ]; then
        preserve_payload_env "$new_install" "$INSTALL_DIR"
    fi

    # --mod-payload: replace the payload root's contents in place and stop
    # here. Everything below (backup/swap, config restore, legacy-file prune)
    # is the standalone-install contract; the payload root must never be mv'd
    # aside or rm -rf'd as a whole, so none of it may run in this mode.
    if [ "${HELIX_MOD_PAYLOAD:-}" = "1" ]; then
        _keep_previous_requested && _refuse_without_kept_copy "payload install" "$extract_dir"
        # shellcheck disable=SC2034  # INSTALL_SWAPPED is read by main.sh (install_state_line)
        INSTALL_SWAPPED=in-place
        if ! payload_replace_contents "$new_install" "${INSTALL_DIR}"; then
            log_error "Payload update failed at ${INSTALL_DIR}; entries already replaced are gone."
            cd / 2>/dev/null || true
            rm -rf "$extract_dir"
            exit 1
        fi
        cd / 2>/dev/null || true
        rm -rf "$extract_dir"
        INSTALL_SWAPPED=swapped
        log_success "Payload contents replaced in place at ${INSTALL_DIR}"
        return 0
    fi

    # Phase 4: Backup existing installation (if present)
    backup_existing_config "$(_config_source_dir)"

    if [ -d "${INSTALL_DIR}" ]; then
        # Under NoNewPrivileges (self-update from in-app), we prefer the
        # atomic swap (mv old; mv new) if the parent dir is writable (service
        # file v0.97.4+ adds ReadWritePaths for it).  Fall back to the racy
        # in-place content replacement only on older service files where the
        # parent is still read-only under ProtectSystem=strict.
        if _has_no_new_privs; then
            # Verify INSTALL_DIR is writable.  Older service files only grant
            # ReadWritePaths to config/, so ProtectSystem=strict blocks writes
            # to the rest.  If so, the ExecStartPre ownership fix in the new
            # service file will resolve this on next restart.
            if ! touch "${INSTALL_DIR}/.update_test" 2>/dev/null; then
                log_error "Cannot write to ${INSTALL_DIR} (read-only under ProtectSystem)."
                log_error "The systemd service file needs updating to allow self-updates."
                log_error "Fix: re-run the installer once with:"
                log_error "  curl -fsSL https://releases.helixscreen.org/install.sh | sh -s -- --update"
                rm -rf "$extract_dir"
                exit 1
            fi
            rm -f "${INSTALL_DIR}/.update_test" 2>/dev/null

            # Test if parent dir is writable — if so, skip the racy in-place
            # path and fall through to the atomic swap below.
            local _parent_dir
            _parent_dir="$(dirname "${INSTALL_DIR}")"
            if touch "${_parent_dir}/.update_test" 2>/dev/null; then
                rm -f "${_parent_dir}/.update_test" 2>/dev/null
                log_info "Parent dir writable — using atomic swap"
                # Fall through to the standard atomic swap path below
            else
                _keep_previous_requested &&
                    _refuse_without_kept_copy "parent directory read-only" "$extract_dir"
                log_info "Self-update: replacing install contents in-place (parent read-only)..."

                # The loops below rm -rf every child of INSTALL_DIR — refuse
                # before the first one touches a mod-owned payload root.
                host_refuse_mod_owned "in-place update of" "$INSTALL_DIR"
                INSTALL_SWAPPED=in-place

                # Remove old contents (except config/).
                # Don't use || true — if rm fails, we must not proceed to mv
                # because mv can't overwrite a non-empty directory.
                local _inplace_failed=false
                for _item in "${INSTALL_DIR}"/*; do
                    [ -e "$_item" ] || continue
                    _base=$(basename "$_item")
                    [ "$_base" = "config" ] && continue
                    if ! rm -rf "$_item"; then
                        log_error "Failed to remove old ${_base}"
                        _inplace_failed=true
                    fi
                done
                # Hidden files too
                for _item in "${INSTALL_DIR}"/.*; do
                    [ -e "$_item" ] || continue
                    _base=$(basename "$_item")
                    case "$_base" in .|..) continue ;; esac
                    rm -rf "$_item" 2>/dev/null || true
                done

                if [ "$_inplace_failed" = true ]; then
                    log_error "In-place update failed. Install may be in a broken state."
                    log_error "Fix: re-run the installer: curl -fsSL https://releases.helixscreen.org/install.sh | sh -s -- --update"
                    rm -rf "$extract_dir"
                    exit 1
                fi

                # Move new contents in (except config/)
                for _item in "${new_install}"/*; do
                    [ -e "$_item" ] || continue
                    _base=$(basename "$_item")
                    [ "$_base" = "config" ] && continue
                    if ! mv "$_item" "${INSTALL_DIR}/${_base}"; then
                        log_error "Failed to install: ${_base}"
                        rm -rf "$extract_dir"
                        exit 1
                    fi
                done
                # Hidden files too
                for _item in "${new_install}"/.*; do
                    [ -e "$_item" ] || continue
                    _base=$(basename "$_item")
                    case "$_base" in .|..) continue ;; esac
                    mv "$_item" "${INSTALL_DIR}/${_base}" 2>/dev/null || true
                done

                # Merge new config defaults without overwriting user files.
                # New versions may ship config files that didn't exist before.
                if [ -d "${new_install}/config" ]; then
                    for _item in "${new_install}/config"/*; do
                        [ -e "$_item" ] || continue
                        _base=$(basename "$_item")
                        if [ ! -e "${INSTALL_DIR}/config/${_base}" ]; then
                            mv "$_item" "${INSTALL_DIR}/config/${_base}" 2>/dev/null || true
                            log_info "Added new config default: ${_base}"
                        elif [ -d "$_item" ] && [ -d "${INSTALL_DIR}/config/${_base}" ]; then
                            # Merge directory contents (e.g. printer_database.d/)
                            for _subitem in "$_item"/*; do
                                [ -e "$_subitem" ] || continue
                                _subbase=$(basename "$_subitem")
                                if [ ! -e "${INSTALL_DIR}/config/${_base}/${_subbase}" ]; then
                                    mv "$_subitem" "${INSTALL_DIR}/config/${_base}/${_subbase}" 2>/dev/null || true
                                fi
                            done
                        fi
                    done
                fi

                rm -rf "$extract_dir"
                INSTALL_SWAPPED=swapped
                log_success "Updated in-place at ${INSTALL_DIR}"
                return 0
            fi
        fi

        # Standard path (fresh install or non-self-update with sudo access):
        # atomic directory swap via rename in parent directory.

        # Sizing: can the install partition hold the old AND new install at once?
        # On a cramped overlay (e.g. K2 /opt) it can't — the old .old copy plus
        # the freshly extracted tree exceeds free space and the move-new-in step
        # fails mid-write with ENOSPC. When tight, relocate the old install to a
        # roomy persistent partition first (option B) so the install fs has room.
        local new_install_mb install_parent install_free_mb swap_need_mb
        new_install_mb=$(_tree_size_mb "$new_install")
        [ -z "$new_install_mb" ] && new_install_mb=0

        install_parent=$(dirname "${INSTALL_DIR}")
        while [ ! -d "$install_parent" ] && [ "$install_parent" != "/" ]; do
            install_parent=$(dirname "$install_parent")
        done
        install_free_mb=$(_fs_free_mb "$install_parent")
        [ -z "$install_free_mb" ] && install_free_mb=0

        # Staged on the install's own filesystem, the new tree is already in
        # the used space and moves in by rename: only the margin is needed.
        swap_need_mb=10
        _swap_is_rename "$new_install" "$install_parent" ||
            swap_need_mb=$(( new_install_mb + swap_need_mb ))

        if [ "$install_free_mb" -lt "$swap_need_mb" ]; then
            _keep_previous_requested &&
                _refuse_without_kept_copy "install partition too full to hold both versions" "$extract_dir"
            # Tight: the install partition can't hold old + new simultaneously.
            roomy=$(detect_rollback_dir "$new_install_mb" "$install_parent") || roomy=""
            if [ -n "$roomy" ]; then
                # Relocate the old install OFF the cramped partition to a roomy,
                # persistent one. The off-partition copy is the rollback source.
                HELIX_OFFSITE_ROLLBACK_DIR="${roomy}/helixscreen-rollback"
                INSTALL_BACKUP="${HELIX_OFFSITE_ROLLBACK_DIR}/helixscreen"
                if [ -e "$INSTALL_BACKUP" ]; then
                    # An earlier update that died after its move left this tree.
                    # If it still holds its own settings they may be the only copy.
                    if install_tree_holds_settings "$INSTALL_BACKUP"; then
                        if ! _set_aside_rollback_tree "$INSTALL_BACKUP"; then
                            log_error "Could not move ${INSTALL_BACKUP} aside; it holds its own settings, so it was left in place"
                            rm -rf "$extract_dir"
                            exit 1
                        fi
                    else
                        rm -rf "$INSTALL_BACKUP" 2>/dev/null || $SUDO rm -rf "$INSTALL_BACKUP" 2>/dev/null || true
                    fi
                fi
                if ! $(file_sudo "$roomy") mkdir -p "$HELIX_OFFSITE_ROLLBACK_DIR" 2>/dev/null; then
                    log_error "Failed to create off-partition rollback dir at ${HELIX_OFFSITE_ROLLBACK_DIR}"
                    rm -rf "$extract_dir"
                    exit 1
                fi
                log_info "Install partition tight (${install_free_mb}MB free, need ~${new_install_mb}MB); staging rollback backup off-partition at ${HELIX_OFFSITE_ROLLBACK_DIR}"

                # Cross-fs move (copy to roomy + delete) frees the install fs.
                # Same ownership rule as the same-fs swap: a mod-owned
                # INSTALL_DIR is not ours to relocate.
                host_refuse_mod_owned "update backup" "$INSTALL_DIR"
                if ! $(path_sudo "${INSTALL_DIR}") mv "${INSTALL_DIR}" "$INSTALL_BACKUP"; then
                    log_error "Failed to relocate existing installation off-partition."
                    rm -rf "$extract_dir"
                    exit 1
                fi
            else
                # Tight and nowhere safe to back up — never delete the old
                # install without a working rollback copy. Fail clean.
                log_error "Not enough space on ${install_parent} (${install_free_mb}MB free) to install this update (~${new_install_mb}MB), and no alternate partition with room for a safe rollback backup was found."
                log_error "Free up space on ${install_parent} and try again."
                rm -rf "$extract_dir"
                exit 1
            fi
        else
            # Roomy: keep the existing same-fs atomic swap behavior.
            if ! backup_install_dir_for_update; then
                log_error "Failed to backup existing installation."
                rm -rf "$extract_dir"
                exit 1
            fi
        fi
    fi

    # Phase 5: Move new install into place
    $(file_sudo "$(dirname "${INSTALL_DIR}")") mkdir -p "$(dirname "${INSTALL_DIR}")"

    # A mv within one filesystem is a rename and needs no free space. Across
    # filesystems it is a copy-then-delete that needs the whole tree's worth —
    # and TMP_DIR is routinely on a different partition now (the K2 stages on
    # /mnt/UDISK and installs to /opt, because /opt is a 240MB overlay).
    #
    # Phase 4 already sized this, but only against the state BEFORE the old
    # install was moved aside. Its tight path relocates the old install
    # off-partition and assumes that freed enough room, which is false whenever
    # the new tree is materially larger than the old one. Re-measure against
    # real free space here, so an impossible copy fails having written nothing
    # instead of dying half-way through with ENOSPC.
    if ! _check_swap_space "${new_install}" "$(dirname "${INSTALL_DIR}")"; then
        _restore_install_backup "space check"
        rm -rf "$extract_dir"
        exit 1
    fi

    if ! $(file_sudo "$(dirname "${INSTALL_DIR}")") mv "${new_install}" "${INSTALL_DIR}"; then
        log_error "Failed to install new release."
        _restore_install_backup "failed swap"
        rm -rf "$extract_dir"
        exit 1
    fi
    # shellcheck disable=SC2034  # read by main.sh (install_state_line)
    INSTALL_SWAPPED=swapped
    # The new tree is live from here on: an automatic install that fails past
    # this point must still go through the rollback guard, so say so now.
    if _keep_previous_requested && [ -n "${HELIX_UPDATE_SWAPPED_FILE:-}" ] && [ -n "${INSTALL_BACKUP:-}" ]; then
        printf 'previous_dir=%s\n' "$INSTALL_BACKUP" > "$HELIX_UPDATE_SWAPPED_FILE" 2>/dev/null ||
            log_warn "Could not record the swap for rollback"
    fi

    # Phase 6: Restore config and settings
    # User's config always takes priority over bundled defaults so customizations
    # survive updates.  Try TMP_DIR backup first; fall back to the .old copy.
    # (Under systemd PrivateTmp=true the TMP_DIR mount can vanish on restart,
    # so the .old directory on the real filesystem acts as a safety net.)
    $(file_sudo "${INSTALL_DIR}") mkdir -p "${INSTALL_DIR}/config" 2>/dev/null || true

    # Does a user config actually exist to restore?  Must match the candidate
    # chain the restore below walks, or the removal here outruns it.
    #
    # The install dir existing is not that test: embedded targets keep logs and
    # cache under it (K1: /usr/data/helixscreen/{logs,cache}), so the directory
    # routinely predates a first install with no config in it.
    _have_restore_candidate=false
    if [ -n "${BACKUP_CONFIG:-}" ] && [ -s "$BACKUP_CONFIG" ]; then
        _have_restore_candidate=true
    elif [ -n "${INSTALL_BACKUP:-}" ] && { [ -f "${INSTALL_BACKUP}/config/settings.json" ] ||
        [ -f "${INSTALL_BACKUP}/config/helixconfig.json" ] ||
        [ -f "${INSTALL_BACKUP}/settings.json" ] ||
        [ -f "${INSTALL_BACKUP}/helixconfig.json" ]; }; then
        _have_restore_candidate=true
    fi

    # Remove the archive's settings.json only when a restore candidate exists.
    # If the restore below then fails, we want the file to be MISSING so that
    # Config::init()'s restore_from_backup() safety net kicks in.  Removing it
    # with nothing to put back instead strands the app with no config at all -
    # and on the preset platforms (k1/k2/cc1/ad5m/ad5x/snapmaker_u1, see
    # mk/cross.mk) that file IS the platform preset carrying display rotation
    # and hardware mapping.
    #
    # Note: helixscreen.env is NOT removed here — there is no Config::init
    # safety net for env files, and the restore step below uses `cp` which
    # overwrites, so leaving the tarball's bundled copy in place gives both
    # behaviors (user backup wins if present, bundled default stays otherwise).
    # Removing it caused the env file to disappear permanently across upgrades
    # when no backup existed (Pi user report 2026-05-13).
    if [ "$_have_restore_candidate" = true ]; then
        rm -f "${INSTALL_DIR}/config/settings.json" 2>/dev/null
    fi

    # _restore_config_file SRC DEST LABEL — copy a single config file with
    # appropriate sudo, logging success or warning on failure.
    _restore_config_file() {
        local _src=$1 _dest=$2 _label=$3
        if $(file_sudo "$(dirname "$_dest")") cp "$_src" "$_dest" 2>/dev/null; then
            log_info "Restored $_label"
        else
            log_warn "Failed to restore $_label"
        fi
    }

    # Restore settings.json — try candidates in priority order (new name, then legacy)
    _config_dest="${INSTALL_DIR}/config/settings.json"
    if [ -n "${BACKUP_CONFIG:-}" ] && [ -s "$BACKUP_CONFIG" ]; then
        _restore_config_file "$BACKUP_CONFIG" "$_config_dest" "settings.json from TMP_DIR backup"
    elif [ -n "${INSTALL_BACKUP:-}" ]; then
        if [ -f "${INSTALL_BACKUP}/config/settings.json" ]; then
            _restore_config_file "${INSTALL_BACKUP}/config/settings.json" "$_config_dest" "settings.json from .old backup"
        elif [ -f "${INSTALL_BACKUP}/config/helixconfig.json" ]; then
            _restore_config_file "${INSTALL_BACKUP}/config/helixconfig.json" "$_config_dest" "settings.json from .old backup (migrated from helixconfig.json)"
        elif [ -f "${INSTALL_BACKUP}/settings.json" ]; then
            _restore_config_file "${INSTALL_BACKUP}/settings.json" "$_config_dest" "settings.json from .old backup (legacy root location)"
        elif [ -f "${INSTALL_BACKUP}/helixconfig.json" ]; then
            _restore_config_file "${INSTALL_BACKUP}/helixconfig.json" "$_config_dest" "settings.json from .old backup (legacy root location)"
        fi
    fi
    if [ ! -f "$_config_dest" ] && [ "$_have_restore_candidate" = true ]; then
        log_warn "Could not restore settings.json from any backup source!"
        log_warn "User configuration may have been lost."
    fi

    if [ "$_have_restore_candidate" = false ]; then
        select_board_preset "$platform"
    fi

    # Mark a packaged config the installer deliberately kept.
    #
    # A packaged settings.json is ambiguous to Config::init(): byte-for-byte the
    # same document ships with a fresh install and is what Moonraker's type:web
    # update leaves behind after its rmtree() destroys the user's copy.  Nothing
    # inside the document, and neither the age nor the richness of the rolling
    # backup, separates the two.  The installer can: it knows there was no user
    # config here.  Moonraker never runs the installer and its rmtree() takes
    # the marker with it, so an absent marker means the config was clobbered and
    # Config::init() should restore the rolling backup over it.
    _fresh_marker="${INSTALL_DIR}/config/.helix-fresh-install"
    if [ "$_have_restore_candidate" = false ] && [ -f "$_config_dest" ]; then
        $(file_sudo "${INSTALL_DIR}/config") touch "$_fresh_marker" 2>/dev/null || true
    else
        $(file_sudo "${INSTALL_DIR}/config") rm -f "$_fresh_marker" 2>/dev/null || true
    fi

    # Restore helixscreen.env — user may have customized HELIX_LOG_LEVEL,
    # MOONRAKER_HOST, etc.  Overwrite the bundled default with their backup.
    _env_dest="${INSTALL_DIR}/config/helixscreen.env"
    if [ -n "${BACKUP_ENV:-}" ] && [ -s "$BACKUP_ENV" ]; then
        _restore_config_file "$BACKUP_ENV" "$_env_dest" "helixscreen.env from TMP_DIR backup"
    elif [ -n "${INSTALL_BACKUP:-}" ] && [ -f "${INSTALL_BACKUP}/config/helixscreen.env" ]; then
        _restore_config_file "${INSTALL_BACKUP}/config/helixscreen.env" "$_env_dest" "helixscreen.env from .old backup"
    fi

    # One-time migration: older env templates shipped `HELIX_LOG_LEVEL=info`
    # uncommented, which silently shadowed the in-app Settings → System → Log
    # Level setting on every restart. Comment it out IFF it still matches the
    # exact old default, so users who deliberately set a different value keep
    # their customization.
    #
    # A mod-managed host never runs it: the env there is the rig's own runtime
    # configuration regardless of what this payload shipped, so the HOST
    # CAPABILITY is the gate. PAYLOAD_ENV_PRESERVED alone is not sufficient --
    # it stays unset when the archive shipped no env at all
    # (preserve_payload_env returns before setting it).
    if [ "${PAYLOAD_ENV_PRESERVED:-0}" != "1" ] \
        && [ "${HOST_SERVICE_MECHANISM:-}" != "mod-managed" ] \
        && [ -f "$_env_dest" ] \
        && grep -q '^HELIX_LOG_LEVEL=info[[:space:]]*$' "$_env_dest"; then
        $(file_sudo "$_env_dest") sed -i 's/^HELIX_LOG_LEVEL=info[[:space:]]*$/#HELIX_LOG_LEVEL=info/' "$_env_dest" 2>/dev/null && \
            log_info "Migrated helixscreen.env: commented out default HELIX_LOG_LEVEL=info (in-app Log Level setting now applies)"
    fi

    # Prune legacy seed files from the .old backup before the restore loop.
    # Older releases shipped these inside config/; current releases ship them
    # under assets/config/ instead. Without this prune, the loop below would
    # restore the *old* shipped versions on top of the new ones — users would
    # be stuck on stale printer_database.json / themes / presets forever.
    # User-state files (settings.json, telemetry_*.json, custom_images/,
    # printer_database.d/, themes/<user-themes>.json, sounds/<user-themes>.json)
    # are untouched.
    if [ -n "${INSTALL_BACKUP:-}" ] && [ -d "${INSTALL_BACKUP}/config" ]; then
        for _legacy_seed in printer_database.json printing_tips.json default_layout.json helix_macros.cfg; do
            $(file_sudo "${INSTALL_BACKUP}/config") rm -f "${INSTALL_BACKUP}/config/${_legacy_seed}" 2>/dev/null || true
        done
        for _legacy_seed_dir in presets print_start_profiles platform; do
            $(file_sudo "${INSTALL_BACKUP}/config") rm -rf "${INSTALL_BACKUP}/config/${_legacy_seed_dir}" 2>/dev/null || true
        done
        # config/sounds/ holds the user's own sound themes (uploaded from Web Setup or
        # dropped in by hand). Releases before the assets/config split shipped their
        # themes there too, exactly these five; only an install of that layout (no
        # assets/config/sounds) can hold such copies, and only those names go. A
        # newer install's config/sounds is the user's alone, whatever a release
        # later ships under the same name.
        if [ -d "${INSTALL_BACKUP}/config/sounds" ] && [ ! -d "${INSTALL_BACKUP}/assets/config/sounds" ]; then
            for _legacy_sound in crocketts_theme default miami_vice minimal retro; do
                $(file_sudo "${INSTALL_BACKUP}/config/sounds") rm -f \
                    "${INSTALL_BACKUP}/config/sounds/${_legacy_sound}.json" 2>/dev/null || true
            done
        fi
        # themes/defaults moved out of themes/; keep user themes (sibling files).
        $(file_sudo "${INSTALL_BACKUP}/config/themes") rm -rf "${INSTALL_BACKUP}/config/themes/defaults" 2>/dev/null || true
        # Transient crash/watchdog state must never be restored. A fresh install
        # ships no crash.txt, so the restore loop below would otherwise copy the
        # old one back on EVERY update — resurrecting the "previously crashed"
        # dialog the user already dismissed (dismiss only rotates crash.txt to
        # crash_1.txt; it does not survive the .old round-trip). crash_history.json
        # is intentionally NOT pruned — it is the dedup store and should persist.
        # .helix-fresh-install is install context, not user data: restoring a
        # stale marker marks an update's restored config as freshly installed.
        $(file_sudo "${INSTALL_BACKUP}/config") rm -f \
            "${INSTALL_BACKUP}/config/crash.txt" \
            "${INSTALL_BACKUP}/config/"crash_*.txt \
            "${INSTALL_BACKUP}/config/crash_report.txt" \
            "${INSTALL_BACKUP}/config/.crash_restart_count" \
            "${INSTALL_BACKUP}/config/.helix-fresh-install" 2>/dev/null || true
    fi

    # Restore any remaining user data from previous config/ (custom_images/,
    # printer_database.d/, user themes, etc.).  Only copies items that don't
    # already exist in the new install so bundled files are never overwritten.
    # Uses [ ! -e ] instead of cp -n for BusyBox compatibility.
    # For directories that exist in both old and new installs (e.g. printer_database.d/),
    # merge at the file level so user additions are preserved alongside new bundled files.
    # The /.* pass alongside the bare glob restores dotfiles (.disabled_services
    # and any other config/.* state) that a bare glob silently skips.
    if [ -n "${INSTALL_BACKUP:-}" ] && [ -d "${INSTALL_BACKUP}/config" ]; then
        for _item in "${INSTALL_BACKUP}/config"/* "${INSTALL_BACKUP}/config"/.*; do
            [ -e "$_item" ] || continue
            _base=$(basename "$_item")
            case "$_base" in .|..) continue ;; esac
            if [ ! -e "${INSTALL_DIR}/config/${_base}" ]; then
                # Item doesn't exist in new install — restore the whole thing
                if $(file_sudo "${INSTALL_DIR}/config") cp -r "$_item" "${INSTALL_DIR}/config/${_base}" 2>/dev/null; then
                    log_info "Restored user data: config/${_base}"
                else
                    log_warn "Failed to restore user data: config/${_base}"
                fi
            elif [ -d "$_item" ] && [ -d "${INSTALL_DIR}/config/${_base}" ]; then
                # Both old and new have this directory — merge individual files
                # (dotfiles included, same /.* pass as the outer loop)
                for _subitem in "$_item"/* "$_item"/.*; do
                    [ -e "$_subitem" ] || continue
                    _subbase=$(basename "$_subitem")
                    case "$_subbase" in .|..) continue ;; esac
                    if [ ! -e "${INSTALL_DIR}/config/${_base}/${_subbase}" ]; then
                        if $(file_sudo "${INSTALL_DIR}/config/${_base}") cp -r "$_subitem" "${INSTALL_DIR}/config/${_base}/${_subbase}" 2>/dev/null; then
                            log_info "Restored user data: config/${_base}/${_subbase}"
                        else
                            log_warn "Failed to restore user data: config/${_base}/${_subbase}"
                        fi
                    fi
                done
            fi
        done
    fi

    # Cleanup — cd out first since we cd'd into extract_dir earlier;
    # removing the CWD causes "getcwd: cannot access parent directories"
    # errors in subsequent commands (#703)
    cd / 2>/dev/null || true
    rm -rf "$extract_dir"

    # Remove legacy files that were shipped in older releases but are no longer needed.
    # Source fonts (.ttf/.otf) are only used by font regen scripts during development,
    # not at runtime. Removes ~35 MB of dead weight on embedded devices.
    local _legacy_removed=0
    for _ext in ttf otf; do
        for _f in "${INSTALL_DIR}"/assets/fonts/*."${_ext}"; do
            [ -f "$_f" ] || continue
            $(file_sudo "${INSTALL_DIR}") rm -f "$_f" 2>/dev/null && _legacy_removed=$((_legacy_removed + 1))
        done
    done
    $(file_sudo "${INSTALL_DIR}") rm -f "${INSTALL_DIR}/assets/fonts/.clang-format" 2>/dev/null && _legacy_removed=$((_legacy_removed + 1))
    [ "$_legacy_removed" -gt 0 ] && log_info "Removed $_legacy_removed legacy dev-only files from assets/fonts"

    log_success "Extracted to ${INSTALL_DIR}"
}

# Reclaim directories an older version left on the wrong filesystem — sized
# against a K2 whose root overlay is ~240MB while /mnt/UDISK is 27.5GB:
#   - caches: thumbnails and modified gcode written under /usr/data, i.e. on
#     the overlay; the app caches on /mnt/UDISK.
#   - scratch dirs: staged downloads from installs interrupted before the
#     scratch dir was removed.
#
# Platforms declare what to reclaim in STALE_CACHE_DIRS; a no-op elsewhere.
#
# SAFETY: same guard shape as the off-partition rollback cleanup below — the
# final path component must be exactly "cache" or name itself an installer
# scratch dir, never a top-level directory and never a mount root.
cleanup_stale_cache_dirs() {
    [ -n "${STALE_CACHE_DIRS:-}" ] || return 0

    local _stale _kind
    for _stale in $STALE_CACHE_DIRS; do
        case "$_stale" in
            /*/*/cache)                 _kind="cache" ;;
            /*/*helixscreen-install*)   _kind="scratch" ;;
            *)
                log_warn "Refusing to remove unexpected reclaim path: $_stale"
                continue
                ;;
        esac

        # Never remove the scratch dir this run is actively staging into.
        if [ -n "${TMP_DIR:-}" ] && [ "$_stale" = "${TMP_DIR%/}" ]; then
            continue
        fi

        [ -d "$_stale" ] || continue

        rm -rf "$_stale" 2>/dev/null || $SUDO rm -rf "$_stale" 2>/dev/null || true
        log_info "Reclaimed stale ${_kind} directory: $_stale"

        # Drop the now-empty parent too, but only if nothing else lives there.
        rmdir "$(dirname "$_stale")" 2>/dev/null || true
    done
    return 0
}

# Remove backup of previous installation (call after service starts successfully)
# Print the directory the operator's files are in right now.
#
# A migrating install is still at its old root when this runs and INSTALL_DIR is
# an empty directory, so reading from INSTALL_DIR would find nothing and hand
# the user a default configuration back.
_config_source_dir() {
    if [ -n "${MIGRATE_FROM_DIR:-}" ] && [ -d "$MIGRATE_FROM_DIR" ]; then
        printf '%s\n' "$MIGRATE_FROM_DIR"
    else
        printf '%s\n' "$INSTALL_DIR"
    fi
}

# Copy the operator's settings and env aside from a live install root.
# Args: $1 = the directory holding the install being replaced
backup_existing_config() {
    _bec_src="$1"
    [ -n "$_bec_src" ] && [ -d "$_bec_src" ] || return 0

    # Newest name first, then the names older installs still carry.
    if [ -f "${_bec_src}/config/settings.json" ]; then
        BACKUP_CONFIG="${TMP_DIR}/settings.json.backup"
        cp "${_bec_src}/config/settings.json" "$BACKUP_CONFIG"
        log_info "Backed up existing configuration (from config/settings.json)"
    elif [ -f "${_bec_src}/config/helixconfig.json" ]; then
        BACKUP_CONFIG="${TMP_DIR}/settings.json.backup"
        cp "${_bec_src}/config/helixconfig.json" "$BACKUP_CONFIG"
        log_info "Backed up existing configuration (from config/helixconfig.json)"
    elif [ -f "${_bec_src}/settings.json" ]; then
        BACKUP_CONFIG="${TMP_DIR}/settings.json.backup"
        cp "${_bec_src}/settings.json" "$BACKUP_CONFIG"
        log_info "Backed up existing configuration (legacy root location)"
    elif [ -f "${_bec_src}/helixconfig.json" ]; then
        BACKUP_CONFIG="${TMP_DIR}/settings.json.backup"
        cp "${_bec_src}/helixconfig.json" "$BACKUP_CONFIG"
        log_info "Backed up existing configuration (legacy root location)"
    fi

    # helixscreen.env carries HELIX_LOG_LEVEL and other operator customizations.
    if [ -f "${_bec_src}/config/helixscreen.env" ]; then
        BACKUP_ENV="${TMP_DIR}/helixscreen.env.backup"
        cp "${_bec_src}/config/helixscreen.env" "$BACKUP_ENV"
        log_info "Backed up existing helixscreen.env"
    fi
}

# Empty the directory the payload is about to occupy.
# A platform whose PREVIOUS_STATE_DIR is its new INSTALL_DIR kept cache/ and
# logs/ exactly where the payload now goes. Anything left there would be
# extracted over and then deleted by the next update, so it all moves to
# STATE_DIR first. Everything moves, not a known list of names: a directory
# becoming a payload root has to be empty of state, whatever is in it.
migrate_previous_state_dir() {
    _mpsd_old="${PREVIOUS_STATE_DIR:-}"
    _mpsd_new="${STATE_DIR:-}"

    [ -n "$_mpsd_old" ] && [ -n "$_mpsd_new" ] || return 0
    [ "$_mpsd_old" != "$_mpsd_new" ] || return 0
    [ -d "$_mpsd_old" ] || return 0
    # Only when the payload is actually taking this directory over.
    [ "$_mpsd_old" = "$INSTALL_DIR" ] || return 0
    # A runnable binary here means this is a payload, not state: the move has
    # already happened and these entries belong to the install.
    if [ -x "${_mpsd_old}/bin/helix-screen" ]; then
        return 0
    fi

    mkdir -p "$_mpsd_new" 2>/dev/null || $SUDO mkdir -p "$_mpsd_new" || return 0
    log_info "Moving state from ${_mpsd_old} to ${_mpsd_new}"

    for _mpsd_entry in "$_mpsd_old"/* "$_mpsd_old"/.[!.]*; do
        [ -e "$_mpsd_entry" ] || continue
        _mpsd_name=$(basename "$_mpsd_entry")
        _mpsd_dest="${_mpsd_new}/${_mpsd_name}"
        # Never clobber: a half-finished move leaves both sides populated, and
        # the older copy is still the operator's data.
        if [ -e "$_mpsd_dest" ]; then
            _mpsd_dest="${_mpsd_dest}.previous"
            log_warn "${_mpsd_new}/${_mpsd_name} already exists; keeping the older copy as ${_mpsd_name}.previous"
        fi
        mv "$_mpsd_entry" "$_mpsd_dest" 2>/dev/null \
            || $SUDO mv "$_mpsd_entry" "$_mpsd_dest" 2>/dev/null \
            || log_warn "Could not move ${_mpsd_entry}"
    done
}

# Rename a state root whose name has to change, payload not involved. This is
# the AD5M's move to a dot-prefixed root: /data is that board's gcodes root,
# so a plain-named state directory shows up in the print-file picker and the
# vendor's own hidden directories (.mod, .thumbs) mark dot-prefixing as the
# local convention. The app performs the same rename at startup, so this
# covers the reinstall path and boxes the app's pass cannot reach.
migrate_state_root() {
    _mst_old="${PREVIOUS_STATE_ROOT:-}"
    _mst_new="${STATE_ROOT:-}"

    [ -n "$_mst_old" ] && [ -n "$_mst_new" ] || return 0
    [ "$_mst_old" != "$_mst_new" ] || return 0
    [ -d "$_mst_old" ] || return 0
    # Only our own spelling, and only a same-parent rename: this must never
    # touch a mount root or a directory some other package owns.
    case "${_mst_old}:${_mst_new}" in
        /*/helixscreen:/*/.helixscreen) ;;
        *)
            log_warn "Refusing unexpected state-root rename: $_mst_old -> $_mst_new"
            return 0 ;;
    esac
    [ "$(dirname "$_mst_old")" = "$(dirname "$_mst_new")" ] || return 0

    if [ -d "$_mst_new" ]; then
        # Both exist: carry the known state subtrees across, never clobber.
        for _mst_sub in cache logs; do
            [ -d "${_mst_old}/${_mst_sub}" ] || continue
            if [ ! -e "${_mst_new}/${_mst_sub}" ]; then
                mv "${_mst_old}/${_mst_sub}" "${_mst_new}/${_mst_sub}" 2>/dev/null \
                    || $SUDO mv "${_mst_old}/${_mst_sub}" "${_mst_new}/${_mst_sub}" 2>/dev/null \
                    || log_warn "Could not move ${_mst_old}/${_mst_sub}"
            fi
        done
        # The rest is either empty scaffolding or the operator's; rmdir takes
        # only the empty case.
        rmdir "$_mst_old" 2>/dev/null || $SUDO rmdir "$_mst_old" 2>/dev/null || true
    else
        mv "$_mst_old" "$_mst_new" 2>/dev/null \
            || $SUDO mv "$_mst_old" "$_mst_new" 2>/dev/null \
            || { log_warn "Could not move state root ${_mst_old}"; return 0; }
        log_info "Moved state root ${_mst_old} -> ${_mst_new}"
    fi
    return 0
}

# The install at INSTALL_DIR is complete enough that an outgoing root may be
# removed: the binary is runnable and the operator's config was carried. Both
# have to pass before the outgoing tree stops being the device's only working
# install. $1 names the kept root in the refusal messages.
replacement_install_verifies() {
    if [ ! -x "${INSTALL_DIR}/bin/helix-screen" ]; then
        log_warn "Keeping ${1:-the old install}: ${INSTALL_DIR} has no runnable binary"
        return 1
    fi
    if [ ! -f "${INSTALL_DIR}/config/settings.json" ]; then
        log_warn "Keeping ${1:-the old install}: configuration was not carried over"
        return 1
    fi
    return 0
}

# Remove the tree an install that has been replaced left behind. Gates: the
# replacement verifies (above), the outgoing path is an install root (final
# component exactly "helixscreen" - never a bare mount or data root), and it
# is not where this run installed.
remove_superseded_install_tree() {
    _rsit_old="${1:-}"
    [ -n "$_rsit_old" ] || return 0
    [ "$_rsit_old" != "$INSTALL_DIR" ] || return 0
    [ -d "$_rsit_old" ] || return 0
    replacement_install_verifies "$_rsit_old" || return 0

    case "$_rsit_old" in
        */helixscreen) ;;
        *)
            log_warn "Refusing to remove unexpected install path: $_rsit_old"
            return 0 ;;
    esac

    rm -rf "$_rsit_old" 2>/dev/null || $SUDO rm -rf "$_rsit_old" 2>/dev/null || true
    log_success "Removed the previous install at ${_rsit_old}"
}

# Remove the tree a migration moved away from.
# Runs after the service is up, so a failure at any earlier step leaves a
# complete and bootable install at the old path.
cleanup_migrated_install() {
    [ -n "${MIGRATE_FROM_DIR:-}" ] || return 0
    remove_superseded_install_tree "$MIGRATE_FROM_DIR"
}

# Remove the payload install the mod's previous default root
# ($HOST_MOD_ROOT/.bin/helixscreen, inside the mod's git tree) left behind:
# its tree on the host and the HOST-side init script an install at that root
# wrote. Left in place, that init fires at boot beside this install's chroot
# init and the two fight over the display - and its stop is name-based, so
# stopping either instance kills both. The tree is tens of MB the mod's data
# partition pays for until the mod's own OTA happens to reap it.
#
# Scope is exactly the one root our own installer used at that era - never a
# discovered path, never the legacy standalone population
# (payload_legacy_adopt_or_warn owns that one). The tree and the init are one
# superseded install: both go, or both stay while the replacement at
# INSTALL_DIR cannot be verified. Runs after the service is up, like
# cleanup_migrated_install.
cleanup_superseded_payload() {
    [ "${HELIX_MOD_PAYLOAD:-}" = "1" ] || return 0
    [ -n "${HOST_MOD_ROOT:-}" ] || return 0

    _csp_old="${HOST_MOD_ROOT}/.bin/helixscreen"
    [ "$_csp_old" != "$INSTALL_DIR" ] || return 0
    replacement_install_verifies "the payload install at ${_csp_old}" || return 0

    # Positive identification before an irreversible delete: the tree must
    # carry our binary. Anything else inside the mod's tree belongs to the
    # mod, and a tree already reaped by the mod's OTA leaves nothing to check.
    if [ -d "$_csp_old" ] && [ ! -x "${_csp_old}/bin/helix-screen" ]; then
        log_warn "Keeping ${_csp_old}: no HelixScreen payload found inside"
        return 0
    fi

    remove_superseded_host_init "$HOST_MOD_ROOT"

    if [ -d "$_csp_old" ]; then
        remove_superseded_install_tree "$_csp_old"
    fi
    return 0
}

cleanup_old_install() {
    # Keep the backup as a last-resort recovery path if the old install had a
    # config that did not come across. Without this guard, a failed Phase 6 +
    # cleanup = permanent config loss. _have_restore_candidate is extract_release's
    # record of whether that config existed; an old dir holding only logs and
    # cache never had one, so its absence afterwards loses nothing.
    if [ "${_have_restore_candidate:-}" = true ] && [ ! -f "${INSTALL_DIR}/config/settings.json" ]; then
        if [ -n "${INSTALL_BACKUP:-}" ] && [ -d "$INSTALL_BACKUP" ]; then
            log_warn "Config not restored: keeping ${INSTALL_BACKUP} for recovery"
        else
            log_warn "Config not restored, and no backup of the previous install remains"
        fi
        return 0
    fi

    # The automatic install's rollback copy stays, and its path goes to the
    # app, which arms the launcher's rollback guard with it.
    _kept_previous=""
    if _keep_previous_requested && [ -n "${INSTALL_BACKUP:-}" ] && [ -d "$INSTALL_BACKUP" ]; then
        case "$INSTALL_BACKUP" in
            "${INSTALL_DIR}.old"|"${INSTALL_DIR}.old."*)
                _kept_previous="$INSTALL_BACKUP"
                if [ -n "${HELIX_UPDATE_PREVIOUS_FILE:-}" ] &&
                    printf 'previous_dir=%s\n' "$_kept_previous" > "$HELIX_UPDATE_PREVIOUS_FILE"; then
                    log_info "Kept the previous installation for rollback: $_kept_previous"
                else
                    log_warn "Kept the previous installation at $_kept_previous, but could not record it for rollback"
                fi
                ;;
        esac
    fi

    # Clean both the standard .old and any timestamped fallback backups.
    # This run's own backup had its settings carried into the new install. One
    # an earlier run left that still holds its own settings may be the only
    # copy of them, so it stays.
    # An empty or root INSTALL_DIR would name ".old" in the working directory.
    case "${INSTALL_DIR:-}" in
        "" | /) log_warn "No install dir; not removing previous installation backups"; return 0 ;;
    esac
    for _backup in "${INSTALL_DIR}.old" "${INSTALL_DIR}.old."*; do
        [ "$_backup" = "$_kept_previous" ] && continue
        if [ "$_backup" != "${INSTALL_BACKUP:-}" ] && install_tree_holds_settings "$_backup"; then
            _warn_kept_settings_tree "Keeping" "$_backup"
            continue
        fi
        if [ -d "$_backup" ]; then
            rm -rf "$_backup" 2>/dev/null || $SUDO rm -rf "$_backup" 2>/dev/null || true
            log_info "Cleaned up previous installation backup: $_backup"
        fi
    done

    # The off-partition rollback backup (option B; tight-space upgrades): this
    # run's, and any an earlier run that stopped after its swap left on a
    # candidate mount, which this run may not have used. An earlier run's tree
    # that still holds its own settings may be the only copy of them (its
    # update died before the new tree moved in), so it stays.
    if [ -n "${HELIX_OFFSITE_ROLLBACK_DIR:-}" ]; then
        _remove_offsite_rollback_dir "$HELIX_OFFSITE_ROLLBACK_DIR"
    fi
    local _coi_mount _coi_dir
    for _coi_mount in ${HELIX_ROLLBACK_CANDIDATES:-$HELIX_ROLLBACK_CANDIDATES_DEFAULT}; do
        _coi_dir="${_coi_mount%/}/helixscreen-rollback"
        [ "$_coi_dir" = "${HELIX_OFFSITE_ROLLBACK_DIR:-}" ] && continue
        if install_tree_holds_settings "${_coi_dir}/helixscreen"; then
            _warn_kept_settings_tree "Keeping" "${_coi_dir}/helixscreen"
            continue
        fi
        _remove_offsite_rollback_dir "$_coi_dir"
    done
}

# Move off-partition rollback tree $1 (<mount>/helixscreen-rollback/helixscreen)
# to the first free <mount>/helixscreen-rollback.kept.<n>, beside the rollback
# dir rather than in it, so no sweep of helixscreen-rollback ever reaches it.
# Says where it went. Returns non-zero if it could not be moved.
_set_aside_rollback_tree() {
    local _sart_base _sart_n=1
    _sart_base="$(dirname "$1")"
    while [ -e "${_sart_base}.kept.${_sart_n}" ]; do
        _sart_n=$((_sart_n + 1))
    done
    mv "$1" "${_sart_base}.kept.${_sart_n}" 2>/dev/null ||
        $SUDO mv "$1" "${_sart_base}.kept.${_sart_n}" 2>/dev/null || return 1
    _warn_kept_settings_tree "Moved aside to" "${_sart_base}.kept.${_sart_n}"
    return 0
}

# Say that install tree $2, which holds its own settings, was kept ($1 says
# how), and how to get the settings back.
_warn_kept_settings_tree() {
    local _wkst_dest="printer_data/config/helixscreen"
    if type klipper_config_dir >/dev/null 2>&1 && [ -n "$(klipper_config_dir)" ]; then
        _wkst_dest="$(klipper_config_dir)/helixscreen"
    fi
    log_warn "$1 $2: an earlier install left its own settings there."
    log_warn "  To restore them, copy $2/config/settings.json and helixscreen.env into ${_wkst_dest}/"
}

# True when $1 may be removed as an off-partition rollback dir.
# CRITICAL SAFETY GUARD: an unguarded rm -rf once wiped a K2's /mnt/UDISK mount
# root. Its final component must be exactly "helixscreen-rollback", so a bare
# mount root never qualifies. Its parent must name something besides slashes,
# so one directly under / is refused (/, //), and a path with a "." or ".."
# component is refused outright, since /./ and /../ spell / too.
_is_rollback_dir_path() {
    case "$1" in
        . | .. | ./* | ../* | */. | */.. | */./* | */../*) return 1 ;;
        *[!/]*/helixscreen-rollback) return 0 ;;
    esac
    return 1
}

# Remove off-partition rollback dir $1 if it exists, through _is_rollback_dir_path.
_remove_offsite_rollback_dir() {
    [ -d "$1" ] || return 0
    if _is_rollback_dir_path "$1"; then
        rm -rf "$1" 2>/dev/null || $SUDO rm -rf "$1" 2>/dev/null || true
        log_info "Cleaned up off-partition rollback backup: $1"
    else
        log_warn "Refusing to remove unexpected rollback path: $1"
    fi
    return 0
}
