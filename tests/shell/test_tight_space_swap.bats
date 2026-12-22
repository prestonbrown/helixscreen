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
#   TMP_DIR         -> ample free space, device /dev/stagefs, so the swap is a copy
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
        # Moving the old install off this disk frees the room it took.
        _free='"$install_free_kb"'
        [ -d '"$INSTALL_DIR"' ] || _free=$((_free + '"$new_install_mb"' * 1024))
        echo "/dev/installfs 1048576 0 $_free 95% '"$install_parent"'" ;;
    *)
        # Default: TMP_DIR, staged on another disk with plenty of room.
        echo "/dev/stagefs 1048576 0 1048576 0% /stage" ;;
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

# Case 1: tight + roomy alternate -> succeeds off-partition

@test "tight + roomy alternate: relocates the old install off-partition, and cleanup removes that copy" {
    setup_existing_install
    create_test_tarball "ad5m"
    local roomy="$BATS_TEST_TMPDIR/roomy"
    mkdir -p "$roomy"
    export HELIX_ROLLBACK_CANDIDATES="$roomy"
    # install fs: 50MB free; new install: 200MB; roomy: 1GB free, another disk.
    mock_df_du "$(dirname "$INSTALL_DIR")" "$roomy" 51200 1048576 200
    extract_release "ad5m" > "$BATS_TEST_TMPDIR/extract.log" 2>&1 || fail "$(cat "$BATS_TEST_TMPDIR/extract.log")"
    [ -f "$INSTALL_DIR/bin/helix-screen" ]
    [ ! -d "${INSTALL_DIR}.old" ]
    [ -f "$roomy/helixscreen-rollback/helixscreen/bin/helix-screen" ]
    grep -q "off-partition" "$BATS_TEST_TMPDIR/extract.log"
    cleanup_old_install
    [ ! -d "$roomy/helixscreen-rollback" ]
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
    grep -qF "copy $roomy/helixscreen-rollback.kept.2/config/settings.json" "$BATS_TEST_TMPDIR/out" \
        || fail "moved it without saying where to restore from: $(cat "$BATS_TEST_TMPDIR/out")"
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

# Case 2: tight + no roomy alternate -> fails early, install untouched

# The only candidates are on the install's own disk or absent.
@test "tight + no roomy alternate: fails early and leaves install intact" {
    setup_existing_install
    create_test_tarball "ad5m"
    local samedev="$BATS_TEST_TMPDIR/opt/samedev"
    mkdir -p "$samedev"
    export HELIX_ROLLBACK_CANDIDATES="$samedev $BATS_TEST_TMPDIR/does-not-exist"
    mock_df_du "$(dirname "$INSTALL_DIR")" "$BATS_TEST_TMPDIR/no-such-mount" 51200 0 200
    run extract_release "ad5m"
    [ "$status" -ne 0 ]
    grep -q "old binary" "$INSTALL_DIR/bin/helix-screen"
    [ -f "$INSTALL_DIR/config/settings.json" ]
    [ ! -d "$samedev/helixscreen-rollback" ]
    [[ "$output" == *"space"* ]]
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

# An update killed after moving the old tree off-partition leaves settings that
# never reached printer_data: the only copy. A tree of links holds nothing.
@test "cleanup_old_install keeps an earlier run's tree only when it holds the only copy of the settings" {
    mkdir -p "$INSTALL_DIR/config" "$BATS_TEST_TMPDIR/printer_data"
    echo '{"user": true}' > "$INSTALL_DIR/config/settings.json"
    echo '{}' > "$BATS_TEST_TMPDIR/printer_data/settings.json"
    local name settings env want tree cfg
    unset HELIX_OFFSITE_ROLLBACK_DIR
    while IFS='|' read -r name settings env want; do
        echo "row: $name"
        tree="$BATS_TEST_TMPDIR/$name/helixscreen-rollback"
        cfg="$tree/helixscreen/config"
        mkdir -p "$cfg"
        if [ "$settings" = file ]; then
            echo '{"only": "copy"}' > "$cfg/settings.json"
        else
            ln -s "$BATS_TEST_TMPDIR/printer_data/settings.json" "$cfg/settings.json"
        fi
        [ -z "$env" ] || echo 'HELIX_KEY=only' > "$cfg/helixscreen.env"
        export HELIX_ROLLBACK_CANDIDATES="$BATS_TEST_TMPDIR/$name"
        run cleanup_old_install
        [ "$status" -eq 0 ] || { echo "row: $name: $output"; return 1; }
        if [ "$want" = stays ]; then
            [ -f "$cfg/settings.json" ] && { [ -z "$env" ] || [ -f "$cfg/helixscreen.env" ]; } ||
                { echo "row: $name: deleted the only copy"; return 1; }
            contains "Keeping $tree" "$output"
        else
            [ ! -e "$tree" ] || { echo "row: $name: kept a tree holding only links"; return 1; }
        fi
        [ "$name" != own-settings ] || contains "copy $cfg/settings.json and helixscreen.env into " "$output"
        [ -f "$BATS_TEST_TMPDIR/printer_data/settings.json" ]
    done <<'ROWS'
own-settings|file|env|stays
only-links|link||goes
unmoved-env|link|env|stays
ROWS
}

@test "cleanup_old_install: an earlier run's .old tree holding its own settings stays, this run's backup and link-only trees go" {
    mkdir -p "$INSTALL_DIR/config"
    echo '{"user": true}' > "$INSTALL_DIR/config/settings.json"
    # This run's backup: its settings were carried into the new install.
    export INSTALL_BACKUP="${INSTALL_DIR}.old.1800000000"
    mkdir -p "$INSTALL_BACKUP/config"
    echo '{"carried": true}' > "$INSTALL_BACKUP/config/settings.json"
    # An earlier run's update died before its settings reached a new tree.
    mkdir -p "${INSTALL_DIR}.old/config"
    echo 'HELIX_KEY=only' > "${INSTALL_DIR}.old/config/helixscreen.env"
    # An earlier run's tree whose settings live in printer_data.
    mkdir -p "${INSTALL_DIR}.old.1700000000/config" "$BATS_TEST_TMPDIR/printer_data"
    echo '{}' > "$BATS_TEST_TMPDIR/printer_data/settings.json"
    ln -s "$BATS_TEST_TMPDIR/printer_data/settings.json" "${INSTALL_DIR}.old.1700000000/config/settings.json"
    unset HELIX_OFFSITE_ROLLBACK_DIR

    run cleanup_old_install

    [ "$status" -eq 0 ]
    [ -f "${INSTALL_DIR}.old/config/helixscreen.env" ] || fail "deleted the only copy of the user's env file"
    [[ "$output" == *"Keeping ${INSTALL_DIR}.old:"* ]] || fail "kept it without saying where: $output"
    [[ "$output" == *"copy ${INSTALL_DIR}.old/config/settings.json and helixscreen.env into "* ]] \
        || fail "kept it without saying how to restore the settings: $output"
    [ ! -e "$INSTALL_BACKUP" ] || fail "kept this run's own backup"
    [ ! -e "${INSTALL_DIR}.old.1700000000" ] || fail "kept a tree holding only links"
    [ -f "$BATS_TEST_TMPDIR/printer_data/settings.json" ]
}

@test "update backup: a stale .old holding settings the live install lacks is moved aside, not removed" {
    mkdir -p "$INSTALL_DIR/config" "$INSTALL_DIR/bin" "${INSTALL_DIR}.old/config"
    echo '{"live": true}' > "$INSTALL_DIR/config/settings.json"
    echo new > "$INSTALL_DIR/bin/helix-screen"
    # An earlier update died before these settings reached a new tree.
    echo '{"only": "copy"}' > "${INSTALL_DIR}.old/config/settings.json"

    run backup_install_dir_for_update

    [ "$status" -eq 0 ]
    [ -f "${INSTALL_DIR}.old/bin/helix-screen" ] || fail "this run's backup did not take the .old name"
    local kept
    kept="$(grep -l '"only": "copy"' "${INSTALL_DIR}".old.*/config/settings.json)" \
        || fail "deleted the only copy of the user's settings"
    [[ "$output" == *"${kept%/config/settings.json}"* ]] || fail "kept it without saying where: $output"
}

@test "update backup: a stale .old whose settings match the live install's is removed" {
    mkdir -p "$INSTALL_DIR/config" "$INSTALL_DIR/bin" "${INSTALL_DIR}.old/config"
    echo '{"same": true}' > "$INSTALL_DIR/config/settings.json"
    echo 'HELIX_KEY=same' > "$INSTALL_DIR/config/helixscreen.env"
    echo new > "$INSTALL_DIR/bin/helix-screen"
    echo '{"same": true}' > "${INSTALL_DIR}.old/config/settings.json"
    echo 'HELIX_KEY=same' > "${INSTALL_DIR}.old/config/helixscreen.env"

    backup_install_dir_for_update

    [ "$INSTALL_BACKUP" = "${INSTALL_DIR}.old" ] || fail "INSTALL_BACKUP='$INSTALL_BACKUP'"
    [ -f "${INSTALL_DIR}.old/bin/helix-screen" ]
    [ -z "$(find "$BATS_TEST_TMPDIR/opt" -maxdepth 1 -name 'helixscreen.old.*')" ] \
        || fail "kept a tree whose settings the live install already has"
}

# A root-owned .old under NoNewPrivileges can be neither moved nor removed.
@test "update backup: a stale .old that cannot be cleared stays, the backup takes a timestamped name" {
    local name cmd
    for name in own-settings unremovable; do
        echo "row: $name"
        rm -rf "$INSTALL_DIR" "$INSTALL_DIR".old*
        mkdir -p "$INSTALL_DIR/config" "$INSTALL_DIR/bin" "${INSTALL_DIR}.old/config"
        echo '{"live": true}' > "$INSTALL_DIR/config/settings.json"
        echo new > "$INSTALL_DIR/bin/helix-screen"
        echo stale > "${INSTALL_DIR}.old/stale-marker"
        if [ "$name" = own-settings ]; then
            echo '{"only": "copy"}' > "${INSTALL_DIR}.old/config/settings.json"
            mv() {
                case "$1" in "${INSTALL_DIR}.old") return 1 ;; esac
                command mv "$@"
            }
        else
            rm() { return 1; }
        fi
        INSTALL_BACKUP=""
        backup_install_dir_for_update
        unset -f mv rm
        [ -f "${INSTALL_DIR}.old/stale-marker" ] || { echo "row: $name: .old was taken"; return 1; }
        [ "$name" != own-settings ] || grep -q '"only": "copy"' "${INSTALL_DIR}.old/config/settings.json"
        case "$INSTALL_BACKUP" in
            "${INSTALL_DIR}".old.[0-9]*) ;;
            *) echo "row: $name: INSTALL_BACKUP='$INSTALL_BACKUP'"; return 1 ;;
        esac
        [ -f "$INSTALL_BACKUP/bin/helix-screen" ] || { echo "row: $name: no backup"; return 1; }
    done
}

# Case 3: cleanup_old_install refuses a non-helixscreen-rollback path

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

# Sizes do not trust allocated blocks: ZFS counts a file written seconds ago as
# about one block until its transaction group commits.

@test "the extract pre-flight sizes the archive by its length, not its allocated blocks" {
    mock_command_script "du" 'echo "1	stub"'
    mock_command_script "df" '
echo "Filesystem  1K-blocks  Used Available Use% Mounted on"
echo "/dev/tmpfs 1048576 0 40960 95% /"
'
    dd if=/dev/zero of="$TMP_DIR/helixscreen.tar.gz" bs=1048576 count=0 seek=20 2>/dev/null

    run extract_release "ad5m"

    [ "$status" -ne 0 ]
    # 2 x 20MB + the 20MB margin; one allocated block would ask for 22MB and pass.
    [[ "$output" == *"needs 60MB"* ]] || fail "unexpected output: $output"
}

@test "staged on the install's own filesystem: the swap is a rename and needs no room for a second copy" {
    setup_existing_install
    create_test_tarball "ad5m"
    export HELIX_ROLLBACK_CANDIDATES="$BATS_TEST_TMPDIR/does-not-exist"
    mock_command_script "du" 'echo "200	stub"'
    # 50MB left once the 200MB tree is unpacked beside the install.
    mock_command_script "df" '
echo "Filesystem  1K-blocks  Used Available Use% Mounted on"
echo "/dev/installfs 1048576 0 51200 95% /"
'

    run extract_release "ad5m"

    [ "$status" -eq 0 ] || fail "$output"
    [ -d "$INSTALL_DIR/ui_xml" ]
    grep -q "old binary" "${INSTALL_DIR}.old/bin/helix-screen"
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

# Args: device and mount point the one rollback candidate reports.
rollback_candidate_on() {
    local cand="$BATS_TEST_TMPDIR/cand"
    mkdir -p "$cand"
    export HELIX_ROLLBACK_CANDIDATES="$cand"
    mock_command_script "df" '
for _path in "$@"; do :; done
echo "Filesystem  1K-blocks  Used Available Use% Mounted on"
case "$_path" in
    '"$cand"'*) echo "'"$1"' 99999999 0 9999999 1% '"$2"'" ;;
    *) echo "/dev/installfs 1048576 0 51200 95% /opt" ;;
esac
'
    run detect_rollback_dir 100 "$BATS_TEST_TMPDIR"
}

@test "detect_rollback_dir takes another disk, never a tmpfs or the install's own disk" {
    local dev want
    while IFS='|' read -r dev want; do
        rollback_candidate_on "$dev" /data
        [ "$([ "$status" -eq 0 ] && echo taken || echo refused)" = "$want" ] ||
            { echo "row: $dev: $output"; return 1; }
    done <<'ROWS'
/dev/otherfs|taken
tmpfs|refused
/dev/installfs|refused
ROWS
}

# The removal guard: only a helixscreen-rollback dir below a named parent.

# However / is spelled, a rollback dir directly under it is never removed.
@test "_is_rollback_dir_path allows only a rollback dir on a named mount" {
    local want p
    while IFS='=' read -r want p; do
        [ "$(_is_rollback_dir_path "$p" && echo allow || echo refuse)" = "$want" ] ||
            { echo "row: '$p': not $want"; return 1; }
    done <<'ROWS'
refuse=/helixscreen-rollback
refuse=//helixscreen-rollback
refuse=///helixscreen-rollback
refuse=/./helixscreen-rollback
refuse=/../helixscreen-rollback
refuse=/.//helixscreen-rollback
refuse=/mnt/../helixscreen-rollback
refuse=./helixscreen-rollback
refuse=helixscreen-rollback
refuse=
refuse=/
refuse=/mnt/UDISK
refuse=/mnt/UDISK/
refuse=/mnt/UDISK/helixscreen-rollback/
refuse=/mnt/UDISK/helixscreen-rollback.kept.1
refuse=/mnt/UDISK/helixscreen-rollback/helixscreen
allow=/mnt/UDISK/helixscreen-rollback
allow=/usr/data/helixscreen-rollback
allow=/media/my disk/helixscreen-rollback
allow=mnt/helixscreen-rollback
ROWS
}
