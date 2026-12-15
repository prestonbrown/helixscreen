#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for the tight-space "option B" rollback relocation in
# scripts/lib/installer/release.sh.
#
# When the install partition can't hold the old + new install at once (e.g. the
# K2 Plus /opt overlay), extract_release() relocates the old install to a roomy
# persistent partition (off-partition rollback backup) before moving the new
# tree in. When tight AND no roomy alternate exists, it must fail early and
# leave the original install untouched.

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

    # Log to stdout so bats 'run' captures messages.
    log_error()   { echo "ERROR: $*"; }
    log_info()    { echo "INFO: $*"; }
    log_success() { echo "OK: $*"; }
    log_warn()    { echo "WARN: $*"; }
}

# Helper: create a valid test tarball (full release tree: bin + ui_xml + assets)
create_test_tarball() {
    local platform=${1:-ad5m}
    local staging="$BATS_TEST_TMPDIR/staging"
    mkdir -p "$staging/helixscreen/bin"
    mkdir -p "$staging/helixscreen/config"
    mkdir -p "$staging/helixscreen/ui_xml"
    mkdir -p "$staging/helixscreen/assets"

    case "$platform" in
        ad5m|k1|pi32)
            create_fake_arm32_elf "$staging/helixscreen/bin/helix-screen"
            ;;
        pi)
            create_fake_aarch64_elf "$staging/helixscreen/bin/helix-screen"
            ;;
    esac
    chmod +x "$staging/helixscreen/bin/helix-screen"

    tar -czf "$TMP_DIR/helixscreen.tar.gz" -C "$staging" helixscreen
    rm -rf "$staging"
}

# Helper: set up a fake existing installation
setup_existing_install() {
    mkdir -p "$INSTALL_DIR/bin"
    mkdir -p "$INSTALL_DIR/config"
    echo "old binary" > "$INSTALL_DIR/bin/helix-screen"
    echo '{"old": true}' > "$INSTALL_DIR/config/settings.json"
}

# Helper: install a df/du mock that reports controlled values keyed off the
# path argument (and df -P for device queries).
#
#   INSTALL_PARENT  -> tight free space, device /dev/installfs
#   ROOMY dir       -> ample free space, device /dev/roomyfs
#   pre-flight TMP  -> ample (so the extract pre-flight check passes)
#
# du -ms <new_install> reports a size LARGER than the install-fs free space so
# the tight branch is taken.
#
# Args: install_parent_path  roomy_path  install_free_kb  roomy_free_kb  new_install_mb
mock_df_du() {
    local install_parent=$1 roomy=$2 install_free_kb=$3 roomy_free_kb=$4 new_install_mb=$5

    mock_command_script "df" '
# df -kP <path> -> col1 is the filesystem device, col4 is 1K-blocks available
_pmode=0
_path=""
for _a in "$@"; do
    case "$_a" in
        -P|-kP) _pmode=1 ;;
        -*) ;;
        *)  _path="$_a" ;;
    esac
done
echo "Filesystem  1K-blocks  Used Available Use% Mounted on"
case "$_path" in
    '"$roomy"'*)
        echo "/dev/roomyfs   99999999 0 '"$roomy_free_kb"' 1% '"$roomy"'" ;;
    '"$install_parent"'*)
        echo "/dev/installfs 1048576 0 '"$install_free_kb"' 95% '"$install_parent"'" ;;
    *)
        # Default (e.g. TMP_DIR pre-flight check) — report plenty of room.
        echo "/dev/installfs 1048576 0 1048576 0% /" ;;
esac
'

    mock_command_script "du" '
# du -ms <new_install>  -> report new install size (MB)
# du -m <archive>       -> archive size for extract pre-flight (report small)
# du -k <archive>       -> validate_archive size check (report >=1024KB)
_path=""
for _a in "$@"; do
    case "$_a" in
        -*) ;;
        *)  _path="$_a" ;;
    esac
done
case "$_path" in
    *extract/helixscreen)
        echo "'"$new_install_mb"'	'"$_path"'" ;;
    *)
        echo "2	'"$_path"'" ;;
esac
'
}

# =============================================================================
# Case 1: tight + roomy alternate -> succeeds off-partition
# =============================================================================

@test "tight + roomy alternate: relocates old install off-partition and succeeds" {
    setup_existing_install
    create_test_tarball "ad5m"

    local roomy="$BATS_TEST_TMPDIR/roomy"
    mkdir -p "$roomy"
    export HELIX_ROLLBACK_CANDIDATES="$roomy"

    local install_parent
    install_parent="$(dirname "$INSTALL_DIR")"

    # install fs: 50MB free; new install: 200MB; roomy: 1GB free, diff device.
    mock_df_du "$install_parent" "$roomy" 51200 1048576 200

    run extract_release "ad5m"
    echo "$output"
    [ "$status" -eq 0 ]

    # New binary landed.
    [ -f "$INSTALL_DIR/bin/helix-screen" ]
    # Rollback backup is off-partition under the roomy dir, NOT at .old
    [ ! -d "${INSTALL_DIR}.old" ]
    [ -d "$roomy/helixscreen-rollback/helixscreen" ]
    [ -f "$roomy/helixscreen-rollback/helixscreen/bin/helix-screen" ]
    # Log mentions the off-partition relocation.
    [[ "$output" == *"off-partition"* ]]
}

@test "tight + roomy alternate: cleanup_old_install removes the off-partition backup" {
    setup_existing_install
    create_test_tarball "ad5m"

    local roomy="$BATS_TEST_TMPDIR/roomy"
    mkdir -p "$roomy"
    export HELIX_ROLLBACK_CANDIDATES="$roomy"

    local install_parent
    install_parent="$(dirname "$INSTALL_DIR")"
    mock_df_du "$install_parent" "$roomy" 51200 1048576 200

    extract_release "ad5m"
    [ -d "$roomy/helixscreen-rollback" ]

    # Config was restored, so cleanup proceeds (not the keep-for-recovery path).
    cleanup_old_install
    [ ! -d "$roomy/helixscreen-rollback" ]
    # The roomy mount root itself must survive.
    [ -d "$roomy" ]
}

@test "tight + roomy alternate: an earlier run's tree holding its own settings is moved aside, not deleted" {
    setup_existing_install
    create_test_tarball "ad5m"
    local roomy="$BATS_TEST_TMPDIR/roomy"
    # A tight update killed after its move left the only copy of these settings.
    mkdir -p "$roomy/helixscreen-rollback/helixscreen/config" "$roomy/helixscreen-rollback.kept.1"
    echo '{"only": "copy"}' > "$roomy/helixscreen-rollback/helixscreen/config/settings.json"
    export HELIX_ROLLBACK_CANDIDATES="$roomy"
    mock_df_du "$(dirname "$INSTALL_DIR")" "$roomy" 51200 1048576 200

    extract_release "ad5m" > "$BATS_TEST_TMPDIR/out" 2>&1 || fail "update failed: $(cat "$BATS_TEST_TMPDIR/out")"

    grep -q '"only": "copy"' "$roomy/helixscreen-rollback.kept.2/config/settings.json" \
        || fail "the earlier tree's settings are gone: $(cat "$BATS_TEST_TMPDIR/out")"
    grep -q "$roomy/helixscreen-rollback.kept.2" "$BATS_TEST_TMPDIR/out" \
        || fail "moved it without saying where: $(cat "$BATS_TEST_TMPDIR/out")"
    grep -q "old binary" "$roomy/helixscreen-rollback/helixscreen/bin/helix-screen" \
        || fail "this run's rollback copy is not the old install"

    cleanup_old_install

    [ ! -e "$roomy/helixscreen-rollback" ]
    [ -f "$roomy/helixscreen-rollback.kept.2/config/settings.json" ] \
        || fail "the verified install's sweep deleted the tree it was moved aside to keep"
}

@test "tight + roomy alternate: an earlier run's tree holding only links is replaced" {
    setup_existing_install
    create_test_tarball "ad5m"
    local roomy="$BATS_TEST_TMPDIR/roomy"
    mkdir -p "$roomy/helixscreen-rollback/helixscreen/config" "$BATS_TEST_TMPDIR/printer_data"
    echo '{}' > "$BATS_TEST_TMPDIR/printer_data/settings.json"
    ln -s "$BATS_TEST_TMPDIR/printer_data/settings.json" \
        "$roomy/helixscreen-rollback/helixscreen/config/settings.json"
    export HELIX_ROLLBACK_CANDIDATES="$roomy"
    mock_df_du "$(dirname "$INSTALL_DIR")" "$roomy" 51200 1048576 200

    extract_release "ad5m" > "$BATS_TEST_TMPDIR/out" 2>&1 || fail "update failed: $(cat "$BATS_TEST_TMPDIR/out")"

    [ -z "$(find "$roomy" -maxdepth 1 -name 'helixscreen-rollback.kept.*')" ] || fail "kept a tree holding only links"
    grep -q "old binary" "$roomy/helixscreen-rollback/helixscreen/bin/helix-screen"
}

@test "tight + roomy alternate: an automatic install that must keep the old tree is refused" {
    setup_existing_install
    create_test_tarball "ad5m"

    local roomy="$BATS_TEST_TMPDIR/roomy"
    mkdir -p "$roomy"
    export HELIX_ROLLBACK_CANDIDATES="$roomy"
    export HELIX_UPDATE_KEEP_PREVIOUS=1

    local install_parent
    install_parent="$(dirname "$INSTALL_DIR")"
    mock_df_du "$install_parent" "$roomy" 51200 1048576 200

    run extract_release "ad5m"
    echo "$output"
    [ "$status" -ne 0 ]
    contains "cannot keep the previous version" "$output"
    grep -q "old binary" "$INSTALL_DIR/bin/helix-screen"
    [ ! -d "$roomy/helixscreen-rollback" ]
}

# =============================================================================
# Case 2: tight + no roomy alternate -> fails early, install untouched
# =============================================================================

@test "tight + no roomy alternate: fails early and leaves install intact" {
    setup_existing_install
    create_test_tarball "ad5m"

    # Candidates: a same-device dir and a nonexistent dir — neither qualifies.
    local samedev="$BATS_TEST_TMPDIR/opt/samedev"
    mkdir -p "$samedev"
    export HELIX_ROLLBACK_CANDIDATES="$samedev $BATS_TEST_TMPDIR/does-not-exist"

    local install_parent
    install_parent="$(dirname "$INSTALL_DIR")"

    # Mock df so install parent is tight AND the candidate reports the SAME
    # device (/dev/installfs) as the install parent -> disqualified.
    mock_command_script "df" '
_pmode=0
_path=""
for _a in "$@"; do
    case "$_a" in
        -P|-kP) _pmode=1 ;;
        -*) ;;
        *)  _path="$_a" ;;
    esac
done
echo "Filesystem  1K-blocks  Used Available Use% Mounted on"
case "$_path" in
    '"$samedev"'*)
        echo "/dev/installfs 1048576 0 51200 95% '"$samedev"'" ;;
    '"$install_parent"'*)
        echo "/dev/installfs 1048576 0 51200 95% '"$install_parent"'" ;;
    *)
        echo "/dev/installfs 1048576 0 1048576 0% /" ;;
esac
'
    mock_command_script "du" '
_path=""
for _a in "$@"; do
    case "$_a" in
        -*) ;;
        *)  _path="$_a" ;;
    esac
done
case "$_path" in
    *extract/helixscreen) echo "200	$_path" ;;
    *) echo "2	$_path" ;;
esac
'

    run extract_release "ad5m"
    echo "$output"
    [ "$status" -ne 0 ]

    # Original install must be untouched (old binary still present).
    [ -f "$INSTALL_DIR/bin/helix-screen" ]
    grep -q "old binary" "$INSTALL_DIR/bin/helix-screen"
    [ -f "$INSTALL_DIR/config/settings.json" ]
    # No off-partition backup created.
    [ ! -d "$samedev/helixscreen-rollback" ]
    # Error mentions space.
    [[ "$output" == *"space"* || "$output" == *"Not enough space"* ]]
}

@test "cleanup_old_install: an off-partition copy an earlier run left is removed, the mount's other files stay" {
    mkdir -p "$INSTALL_DIR/config"
    echo '{"user": true}' > "$INSTALL_DIR/config/settings.json"
    local roomy="$BATS_TEST_TMPDIR/roomy"
    mkdir -p "$roomy/helixscreen-rollback/helixscreen/bin" "$roomy/helixscreen-rollback.keep"
    echo user > "$roomy/user-file"
    export HELIX_ROLLBACK_CANDIDATES="$roomy $BATS_TEST_TMPDIR/does-not-exist"
    unset HELIX_OFFSITE_ROLLBACK_DIR

    cleanup_old_install

    [ ! -e "$roomy/helixscreen-rollback" ] || fail "stale off-partition copy kept"
    [ -f "$roomy/user-file" ]
    [ -d "$roomy/helixscreen-rollback.keep" ]
}

@test "cleanup_old_install: an earlier run's off-partition tree holding its own settings stays, one holding links goes" {
    mkdir -p "$INSTALL_DIR/config"
    echo '{"user": true}' > "$INSTALL_DIR/config/settings.json"
    # An update killed after moving the old tree off-partition: the settings
    # never moved to printer_data, so this is the only copy.
    local stranded="$BATS_TEST_TMPDIR/stranded/helixscreen-rollback/helixscreen/config"
    mkdir -p "$stranded"
    echo '{"only": "copy"}' > "$stranded/settings.json"
    echo 'HELIX_KEY=only' > "$stranded/helixscreen.env"
    # One whose settings live in printer_data holds only links to them.
    local linked="$BATS_TEST_TMPDIR/linked/helixscreen-rollback/helixscreen/config"
    mkdir -p "$linked" "$BATS_TEST_TMPDIR/printer_data"
    echo '{}' > "$BATS_TEST_TMPDIR/printer_data/settings.json"
    ln -s "$BATS_TEST_TMPDIR/printer_data/settings.json" "$linked/settings.json"
    export HELIX_ROLLBACK_CANDIDATES="$BATS_TEST_TMPDIR/stranded $BATS_TEST_TMPDIR/linked"
    unset HELIX_OFFSITE_ROLLBACK_DIR

    run cleanup_old_install

    [ "$status" -eq 0 ]
    [ -f "$stranded/settings.json" ] || fail "deleted the only copy of the user's settings"
    [ -f "$stranded/helixscreen.env" ]
    [[ "$output" == *"Keeping $BATS_TEST_TMPDIR/stranded/helixscreen-rollback"* ]] \
        || fail "kept it without saying where: $output"
    [ ! -e "$BATS_TEST_TMPDIR/linked/helixscreen-rollback" ] || fail "kept a tree holding only links"
    [ -f "$BATS_TEST_TMPDIR/printer_data/settings.json" ]
}

@test "cleanup_old_install: an earlier run's tree whose env file never moved to printer_data stays" {
    mkdir -p "$INSTALL_DIR/config"
    echo '{"user": true}' > "$INSTALL_DIR/config/settings.json"
    # setup_config_symlink moved settings.json, then could not copy the env file.
    local stranded="$BATS_TEST_TMPDIR/stranded/helixscreen-rollback/helixscreen/config"
    mkdir -p "$stranded" "$BATS_TEST_TMPDIR/printer_data"
    echo '{}' > "$BATS_TEST_TMPDIR/printer_data/settings.json"
    ln -s "$BATS_TEST_TMPDIR/printer_data/settings.json" "$stranded/settings.json"
    echo 'HELIX_KEY=only' > "$stranded/helixscreen.env"
    export HELIX_ROLLBACK_CANDIDATES="$BATS_TEST_TMPDIR/stranded"
    unset HELIX_OFFSITE_ROLLBACK_DIR

    run cleanup_old_install

    [ "$status" -eq 0 ]
    [ -f "$stranded/helixscreen.env" ] || fail "deleted the only copy of the user's env file"
}

# =============================================================================
# Case 3: cleanup_old_install refuses a non-helixscreen-rollback path
# =============================================================================

@test "cleanup_old_install: refuses to remove a non-helixscreen-rollback path" {
    mkdir -p "$INSTALL_DIR/config"
    echo '{"user": true}' > "$INSTALL_DIR/config/settings.json"

    local bogus="$BATS_TEST_TMPDIR/some-mount-root"
    mkdir -p "$bogus"
    export HELIX_OFFSITE_ROLLBACK_DIR="$bogus"

    run cleanup_old_install
    echo "$output"
    [ "$status" -eq 0 ]
    # The dir must still exist — it was NOT removed.
    [ -d "$bogus" ]
    [[ "$output" == *"Refusing"* ]]
}

# =============================================================================
# Sizes do not trust allocated blocks: ZFS counts a file written seconds ago as
# about one block until its transaction group commits.
# =============================================================================

@test "the extract pre-flight sizes the archive by its length, not its allocated blocks" {
    mock_command_script "du" 'echo "1	stub"'
    mock_command_script "df" '
echo "Filesystem  1K-blocks  Used Available Use% Mounted on"
echo "/dev/tmpfs 1048576 0 40960 95% /"
'
    dd if=/dev/zero of="$TMP_DIR/helixscreen.tar.gz" bs=1048576 count=0 seek=20 2>/dev/null

    run extract_release "ad5m"

    [ "$status" -ne 0 ]
    # 3 x 20MB + the 20MB margin; one allocated block would ask for 23MB and pass.
    [[ "$output" == *"need 80MB"* ]] || fail "unexpected output: $output"
}

@test "the install-partition check sizes the new tree by the larger of allocated and apparent" {
    setup_existing_install
    create_test_tarball "ad5m"
    export HELIX_ROLLBACK_CANDIDATES="$BATS_TEST_TMPDIR/does-not-exist"
    local install_parent
    install_parent="$(dirname "$INSTALL_DIR")"
    mock_command_script "du" '
case " $* " in
    *" --apparent-size "*) echo "500	stub" ;;
    *) echo "1	stub" ;;
esac
'
    mock_command_script "df" '
for _path in "$@"; do :; done
echo "Filesystem  1K-blocks  Used Available Use% Mounted on"
case "$_path" in
    '"$install_parent"'*) echo "/dev/installfs 1048576 0 102400 90% '"$install_parent"'" ;;
    *) echo "/dev/tmpfs 99999999 0 9999999 1% /" ;;
esac
'

    run extract_release "ad5m"

    [ "$status" -ne 0 ]
    # 100MB free holds one allocated MB, not the 500MB tree.
    [[ "$output" == *"(~500MB)"* ]] || fail "unexpected output: $output"
    [ -f "$INSTALL_DIR/bin/helix-screen" ]
}

# =============================================================================
# A root mount, however it is spelled, never names a rollback dir to remove.
# Runs in a fake root (user + mount namespace, chroot), so the /helixscreen-rollback
# it plants is never the host's.
# =============================================================================

@test "cleanup_old_install: a rollback dir directly under / is never removed, however / is spelled" {
    command -v unshare >/dev/null 2>&1 || skip "unshare not available"
    local chroot_bin
    chroot_bin=$(PATH="$PATH:/usr/sbin:/sbin" command -v chroot) || skip "chroot not available"
    unshare --user --map-root-user --mount true 2>/dev/null \
        || skip "user+mount namespaces not permitted"
    local root="$BATS_TEST_TMPDIR/fakeroot" d
    mkdir -p "$root/usr" "$root/dev" "$root/wt" "$root/opt" "$root/helixscreen-rollback/helixscreen/bin"
    touch "$root/dev/null"
    for d in bin sbin lib lib32 lib64 libx32; do
        if [ -L "/$d" ]; then
            ln -s "$(readlink "/$d")" "$root/$d"
        elif [ -d "/$d" ]; then
            mkdir -p "$root/$d"
        fi
    done

    run unshare --user --map-root-user --mount bash -c '
        root=$1 wt=$2 chroot_bin=$3
        # A private mount namespace: step out of the suite sandbox for these mounts.
        unset -f mount 2>/dev/null || true
        [ -z "${HELIX_TEST_SANDBOX_BIN:-}" ] || PATH="${PATH//$HELIX_TEST_SANDBOX_BIN:/}"
        for d in usr bin sbin lib lib32 lib64 libx32; do
            if [ -d "$root/$d" ] && [ ! -L "$root/$d" ]; then
                mount --rbind "/$d" "$root/$d" || exit 90
            fi
        done
        mount --bind /dev/null "$root/dev/null" || exit 90
        mount --bind "$wt" "$root/wt" || exit 90
        exec "$chroot_bin" "$root" /bin/bash -c "
            . /wt/scripts/lib/installer/common.sh
            . /wt/scripts/lib/installer/host_profile.sh
            _has_no_new_privs() { return 1; }
            . /wt/scripts/lib/installer/release.sh
            log_info() { echo \"INFO: \$*\"; }
            log_warn() { echo \"WARN: \$*\"; }
            INSTALL_DIR=/opt/helixscreen SUDO= _have_restore_candidate=false
            HELIX_ROLLBACK_CANDIDATES=\"/ //\" HELIX_OFFSITE_ROLLBACK_DIR=/helixscreen-rollback
            cleanup_old_install
        "
    ' _ "$root" "$PWD" "$chroot_bin"

    [ "$status" -ne 90 ] || fail "could not build the fake root: $output"
    [ "$status" -eq 0 ] || fail "cleanup_old_install failed: $output"
    [ -d "$root/helixscreen-rollback/helixscreen/bin" ] || fail "removed /helixscreen-rollback: $output"
}
