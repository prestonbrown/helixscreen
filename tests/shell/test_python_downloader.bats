#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for the pure-Python download/extraction fallback in
# scripts/lib/installer/common.sh (_has_python) and
# scripts/lib/installer/release.sh (_py_fetch, _py_download,
# _py_unzip_test, _py_unzip_extract).
#
# These exercise the fallback used on platforms that lack curl/wget/unzip
# but ship python3 (e.g. recent Creality K2 Tina/OpenWrt firmware).

COMMON_SH="scripts/lib/installer/common.sh"
HOST_PROFILE_SH="scripts/lib/installer/host_profile.sh"
RELEASE_SH="scripts/lib/installer/release.sh"

setup() {
    source tests/shell/helpers.bash
    export GITHUB_REPO="prestonbrown/helixscreen"

    # Source common.sh (provides _has_python) then release.sh (provides _py_*).
    # host_profile.sh sits between them in the bundle's module order: common.sh's
    # guards call into it, and a missing module is a 127 behind a later `|| true`.
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    source "$COMMON_SH"
    source "$HOST_PROFILE_SH"

    # release.sh references _has_no_new_privs (defined in service.sh); stub it.
    _has_no_new_privs() { return 1; }

    unset _HELIX_RELEASE_SOURCED
    source "$RELEASE_SH"

    # helpers.bash stubs log_* as no-ops; echo so we can assert on messages.
    log_error() { echo "ERROR: $*"; }
    log_info()  { echo "INFO: $*"; }
    export -f log_error log_info

    export TMP_DIR="$BATS_TEST_TMPDIR/tmp"
    mkdir -p "$TMP_DIR"

    # These tests require a python interpreter with ssl + urllib (CI has one).
    if ! command -v python3 >/dev/null 2>&1 && ! command -v python >/dev/null 2>&1; then
        skip "no python interpreter available"
    fi
}

# Pick whichever python is present (CI standard is python3).
PY() { if command -v python3 >/dev/null 2>&1; then echo python3; else echo python; fi; }

# Build a flat zip with controlled permission bits via python's zipfile, so
# external_attr carries the unix mode. bin/helix-screen is stored 0644
# (deliberately NON-executable) to exercise the bin/ exec-forcing logic.
make_zip() {
    local zip=$1
    "$(PY)" - "$zip" <<'PY'
import sys, zipfile
z = zipfile.ZipFile(sys.argv[1], "w")
def add(name, data, mode):
    zi = zipfile.ZipInfo(name)
    zi.external_attr = (mode & 0o7777) << 16
    z.writestr(zi, data)
add("bin/helix-screen", "#!/bin/sh\n", 0o644)   # deliberately NON-executable
add("config/settings.json", "{}", 0o644)
z.close()
PY
}

# _has_python

# _py_fetch

@test "_py_fetch and _py_download return a good source's body and fail on a missing one" {
    local src="$TMP_DIR/src.bin" missing="file://$TMP_DIR/does_not_exist"
    printf 'helix-fetch-marker-12345\n' > "$src"
    run _py_fetch "file://$src"
    [ "$status" -eq 0 ]
    [[ "$output" == *"helix-fetch-marker-12345"* ]] || { echo "$output"; false; }
    run _py_fetch "$missing"
    [ "$status" -ne 0 ]
    run _py_download "file://$src" "$TMP_DIR/dest.bin"
    [ "$status" -eq 0 ]
    grep -q "helix-fetch-marker" "$TMP_DIR/dest.bin"
    run _py_download "$missing" "$TMP_DIR/dest_missing.bin"
    [ "$status" -ne 0 ]
    [ ! -s "$TMP_DIR/dest_missing.bin" ]
}

# _py_download

# _py_unzip_test

# A K2 with no curl installs through these.
@test "a zip extracts with only its bin/ files executable, and a non-zip is rejected" {
    local zip="$TMP_DIR/good.zip" dest="$TMP_DIR/out"
    make_zip "$zip"
    mkdir -p "$dest"
    run _py_unzip_test "$zip"
    [ "$status" -eq 0 ]
    run _py_unzip_extract "$zip" "$dest"
    [ "$status" -eq 0 ]
    [ -x "$dest/bin/helix-screen" ]
    [ -f "$dest/config/settings.json" ]
    [ ! -x "$dest/config/settings.json" ]
    echo "this is not a zip archive" > "$TMP_DIR/garbage.zip"
    run _py_unzip_test "$TMP_DIR/garbage.zip"
    [ "$status" -ne 0 ]
}

# _py_unzip_extract
