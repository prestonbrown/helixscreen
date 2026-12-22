#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for atomic swap vs in-place update during self-update.
# Verifies that extract_release() uses atomic swap when the parent dir is
# writable (new service file with ReadWritePaths for parent), and falls back
# to in-place content replacement when it's not.

RELEASE_SH="scripts/lib/installer/release.sh"

setup() {
    source tests/shell/helpers.bash
    export GITHUB_REPO="prestonbrown/helixscreen"

    # Source common.sh for file_sudo() which release.sh calls, and
    # host_profile.sh for the mod-ownership guard its update paths call
    # (production always ships both — bundle-installer.sh emits them in that
    # order).
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    source scripts/lib/installer/common.sh
    source scripts/lib/installer/host_profile.sh

    # Stub _has_no_new_privs (defined in service.sh) — tests never run under
    # systemd's NoNewPrivileges, so always return false
    _has_no_new_privs() { return 1; }

    source "$RELEASE_SH"

    export TMP_DIR="$BATS_TEST_TMPDIR/tmp"
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export SUDO=""
    export BACKUP_CONFIG=""
    # cleanup_old_install sweeps every rollback mount; keep it off the host.
    export HELIX_ROLLBACK_CANDIDATES="$BATS_TEST_TMPDIR/no-rollback-mount"

    mkdir -p "$TMP_DIR"

    # Override log stubs to write to stdout (bats 'run' captures stdout)
    log_error()   { echo "ERROR: $*"; }
    log_info()    { echo "INFO: $*"; }
    log_success() { echo "OK: $*"; }
    log_warn()    { echo "WARN: $*"; }
}

# Helper: create a valid test tarball; $2, if given, is a new config default.
create_test_tarball() {
    local platform=${1:-pi}
    local staging="$BATS_TEST_TMPDIR/staging"
    mkdir -p "$staging/helixscreen/bin"
    mkdir -p "$staging/helixscreen/config"
    mkdir -p "$staging/helixscreen/ui_xml"
    mkdir -p "$staging/helixscreen/assets"
    echo "new content" > "$staging/helixscreen/ui_xml/test.xml"

    case "$platform" in
        ad5m|k1|pi32)
            create_fake_arm32_elf "$staging/helixscreen/bin/helix-screen"
            ;;
        pi)
            create_fake_aarch64_elf "$staging/helixscreen/bin/helix-screen"
            ;;
    esac
    chmod +x "$staging/helixscreen/bin/helix-screen"

    [ -z "${2:-}" ] || echo "$2" > "$staging/helixscreen/config/new_feature.json"

    tar -czf "$TMP_DIR/helixscreen.tar.gz" -C "$staging" helixscreen
    rm -rf "$staging"
}

# Helper: set up a fake existing installation
setup_existing_install() {
    mkdir -p "$INSTALL_DIR/bin"
    mkdir -p "$INSTALL_DIR/config"
    mkdir -p "$INSTALL_DIR/ui_xml"
    echo "old binary" > "$INSTALL_DIR/bin/helix-screen"
    echo '{"old": true}' > "$INSTALL_DIR/config/settings.json"
    echo "old xml" > "$INSTALL_DIR/ui_xml/old.xml"
}

# Mock _has_no_new_privs to simulate running under systemd NoNewPrivileges
mock_no_new_privs() {
    _has_no_new_privs() { return 0; }
}

# Mock _has_no_new_privs to simulate running without NoNewPrivileges (SSH)
mock_has_privs() {
    _has_no_new_privs() { return 1; }
}

# A 10MB archive needs 2 x 10 + 20 = 40MB free to unpack.
stage_10mb_archive() {
    setup_existing_install
    create_test_tarball "pi"
    # gzip ignores zero padding after the stream, so the archive still unpacks.
    truncate -s 10M "$TMP_DIR/helixscreen.tar.gz"
}

@test "extraction needs twice the archive plus 20MB free, and says both figures when refused" {
    stage_10mb_archive
    _fs_free_mb() { echo 39; }
    run extract_release "pi"
    [ "$status" -ne 0 ]
    local first
    first=$(printf '%s\n' "$output" | grep -m1 '^ERROR:')
    [[ "$first" == *"39MB free"* && "$first" == *"needs 40MB"* ]] || fail "$output"
    grep -q "old binary" "$INSTALL_DIR/bin/helix-screen"

    _fs_free_mb() { echo 40; }
    run extract_release "pi"
    [ "$status" -eq 0 ] || fail "$output"
    [ -f "$INSTALL_DIR/ui_xml/test.xml" ]
}

@test "atomic update, with and without NoNewPrivileges: config kept, contents replaced, old tree aside" {
    local privs
    for privs in mock_no_new_privs mock_has_privs; do
        rm -rf "$INSTALL_DIR" "${INSTALL_DIR}.old"
        setup_existing_install
        create_test_tarball "pi"
        $privs

        run _extract_reporting_swap "pi"
        [ "$status" -eq 0 ] || fail "$privs: $output"
        contains "SWAPPED=swapped" "$output"
        [ -f "$INSTALL_DIR/bin/helix-screen" ]
        grep -q '"old"' "$INSTALL_DIR/config/settings.json" || fail "$privs: config lost"
        grep -q "new content" "$INSTALL_DIR/ui_xml/test.xml" || fail "$privs: not replaced"
        [ -f "${INSTALL_DIR}.old/ui_xml/old.xml" ] || fail "$privs: no .old tree"
        lacks "parent read-only" "$output"
        # The parent-writability probe runs only under NoNewPrivileges.
        case "$privs:$output" in
            mock_no_new_privs:*"Parent dir writable"*) ;;
            mock_no_new_privs:*) fail "$privs: atomic swap not reported: $output" ;;
            *"Parent dir writable"*) fail "$privs: probed the parent: $output" ;;
        esac
    done
}

@test "read-only parent: in-place update keeps config, replaces the rest, merges new defaults" {
    setup_existing_install
    mock_no_new_privs
    create_test_tarball "pi" '{"new_default": true}'

    chmod a-w "$BATS_TEST_TMPDIR/opt"
    run _extract_reporting_swap "pi"
    chmod u+w "$BATS_TEST_TMPDIR/opt"

    [ "$status" -eq 0 ] || fail "$output"
    contains "parent read-only" "$output"
    contains "SWAPPED=swapped" "$output"
    [ ! -d "${INSTALL_DIR}.old" ]
    [ -f "$INSTALL_DIR/bin/helix-screen" ]
    grep -q "new content" "$INSTALL_DIR/ui_xml/test.xml"
    [ ! -f "$INSTALL_DIR/ui_xml/old.xml" ]
    grep -q '"old"' "$INSTALL_DIR/config/settings.json"
    grep -q '"new_default"' "$INSTALL_DIR/config/new_feature.json"
}

# INSTALL_DIR not writable under NoNewPrivileges

@test "self-update: fails gracefully when INSTALL_DIR is read-only" {
    setup_existing_install
    create_test_tarball "pi"
    mock_no_new_privs

    # Make INSTALL_DIR itself read-only
    chmod a-w "$INSTALL_DIR"

    run extract_release "pi"

    # Restore for cleanup
    chmod u+w "$INSTALL_DIR"

    [ "$status" -ne 0 ]
    [[ "$output" == *"Cannot write to"* ]]
}

# The swap mark the failure report reads (INSTALL_SWAPPED)

# extract_release, then print the mark whether it returned or exited.
_extract_reporting_swap() {
    trap 'echo "SWAPPED=${INSTALL_SWAPPED:-}"' EXIT
    extract_release "$1"
}

@test "swap mark: a fresh install marks the new tree as landed" {
    create_test_tarball "pi"
    run _extract_reporting_swap pi
    [ "$status" -eq 0 ]
    contains "SWAPPED=swapped" "$output"
}

@test "swap mark: an in-place update that fails midway says so" {
    setup_existing_install
    create_test_tarball "pi"
    mock_no_new_privs
    chmod a-w "$BATS_TEST_TMPDIR/opt" "$INSTALL_DIR/ui_xml"
    run _extract_reporting_swap pi
    chmod u+w "$BATS_TEST_TMPDIR/opt" "$INSTALL_DIR/ui_xml"
    [ "$status" -ne 0 ]
    contains "SWAPPED=in-place" "$output"
}

@test "swap mark: a release that never extracts leaves no mark" {
    setup_existing_install
    echo "not a tarball" > "$TMP_DIR/helixscreen.tar.gz"
    run _extract_reporting_swap pi
    [ "$status" -ne 0 ]
    contains "SWAPPED=" "$output"
    lacks "SWAPPED=swapped" "$output"
    lacks "SWAPPED=in-place" "$output"
}

# Automatic install: keep the previous version for rollback (#1304)

@test "keep previous: the swap is recorded as the new tree goes live, and the old tree survives cleanup" {
    setup_existing_install
    create_test_tarball "pi"
    mock_no_new_privs
    export HELIX_UPDATE_KEEP_PREVIOUS=1
    export HELIX_UPDATE_PREVIOUS_FILE="$BATS_TEST_TMPDIR/previous"
    export HELIX_UPDATE_SWAPPED_FILE="$BATS_TEST_TMPDIR/swapped"

    extract_release "pi"
    [ "$(cat "$HELIX_UPDATE_SWAPPED_FILE")" = "previous_dir=${INSTALL_DIR}.old" ]
    cleanup_old_install

    [ -f "${INSTALL_DIR}.old/ui_xml/old.xml" ]
    grep -q "old binary" "${INSTALL_DIR}.old/bin/helix-screen"
    [ "$(cat "$HELIX_UPDATE_PREVIOUS_FILE")" = "previous_dir=${INSTALL_DIR}.old" ]
}

@test "keep previous: not asked, the old tree is removed and nothing is recorded" {
    setup_existing_install
    create_test_tarball "pi"
    mock_no_new_privs
    export HELIX_UPDATE_PREVIOUS_FILE="$BATS_TEST_TMPDIR/previous"
    export HELIX_UPDATE_SWAPPED_FILE="$BATS_TEST_TMPDIR/swapped"

    extract_release "pi"
    cleanup_old_install

    [ ! -d "${INSTALL_DIR}.old" ]
    [ ! -e "$HELIX_UPDATE_PREVIOUS_FILE" ]
    [ ! -e "$HELIX_UPDATE_SWAPPED_FILE" ]
}

@test "keep previous: an update that would replace in place is refused, untouched and unrecorded" {
    setup_existing_install
    create_test_tarball "pi"
    mock_no_new_privs
    export HELIX_UPDATE_KEEP_PREVIOUS=1
    export HELIX_UPDATE_SWAPPED_FILE="$BATS_TEST_TMPDIR/swapped"
    chmod a-w "$BATS_TEST_TMPDIR/opt"

    run extract_release "pi"
    chmod u+w "$BATS_TEST_TMPDIR/opt"

    [ "$status" -ne 0 ]
    contains "cannot keep the previous version" "$output"
    grep -q "old binary" "$INSTALL_DIR/bin/helix-screen"
    [ -f "$INSTALL_DIR/ui_xml/old.xml" ]
    [ ! -e "$HELIX_UPDATE_SWAPPED_FILE" ]
}

@test "keep previous: a payload install is refused untouched" {
    setup_existing_install
    create_test_tarball "pi"
    export HELIX_UPDATE_KEEP_PREVIOUS=1
    export HELIX_MOD_PAYLOAD=1

    run extract_release "pi"

    [ "$status" -ne 0 ]
    contains "cannot keep the previous version" "$output"
    grep -q "old binary" "$INSTALL_DIR/bin/helix-screen"
}

@test "keep previous: a swap whose final move fails records no swap" {
    setup_existing_install
    create_test_tarball "pi"
    mock_no_new_privs
    export HELIX_UPDATE_KEEP_PREVIOUS=1
    export HELIX_UPDATE_SWAPPED_FILE="$BATS_TEST_TMPDIR/swapped"
    # The move of the new tree into place fails; the old one is put back.
    mv() {
        case "$1" in
            */extract*/helixscreen) return 1 ;;
        esac
        command mv "$@"
    }

    run extract_release "pi"

    [ "$status" -ne 0 ]
    contains "Failed to install new release" "$output"
    [ ! -e "$HELIX_UPDATE_SWAPPED_FILE" ]
    grep -q "old binary" "$INSTALL_DIR/bin/helix-screen"
}
