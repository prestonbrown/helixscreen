#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for extract_release() safe rollback in scripts/lib/installer/release.sh

RELEASE_SH="scripts/lib/installer/release.sh"

setup() {
    source tests/shell/helpers.bash
    export GITHUB_REPO="prestonbrown/helixscreen"

    # Source common.sh for file_sudo() which release.sh calls
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    source scripts/lib/installer/common.sh
    source scripts/lib/installer/host_profile.sh

    # Stub _has_no_new_privs (defined in service.sh) — tests never run under
    # systemd's NoNewPrivileges, so always return false
    _has_no_new_privs() { return 1; }

    source "$RELEASE_SH"

    # Set up isolated test environment
    export TMP_DIR="$BATS_TEST_TMPDIR/tmp"
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export SUDO=""
    export BACKUP_CONFIG=""
    # cleanup_old_install sweeps every rollback mount; keep it off the host.
    export HELIX_ROLLBACK_CANDIDATES="$BATS_TEST_TMPDIR/no-rollback-mount"

    mkdir -p "$TMP_DIR"
}

# A release tree in $STAGING: a fake ELF for the arch plus every top-level
# entry extract_release requires (bin/helix-screen, ui_xml/, assets/). A case
# adds or removes entries, then pack_release tars it.
stage_release() { # arm32|aarch64|mips
    STAGING="$BATS_TEST_TMPDIR/staging/helixscreen"
    rm -rf "${STAGING%/*}"
    mkdir -p "$STAGING/bin" "$STAGING/config" "$STAGING/ui_xml" "$STAGING/assets"
    "create_fake_${1}_elf" "$STAGING/bin/helix-screen"
    chmod +x "$STAGING/bin/helix-screen"
}

pack_release() {
    tar -czf "$TMP_DIR/helixscreen.tar.gz" -C "${STAGING%/*}" helixscreen
    rm -rf "${STAGING%/*}"
}

create_test_tarball() {
    case "$1" in pi) stage_release aarch64 ;; *) stage_release arm32 ;; esac
    pack_release
}

# Platform release archives ship config/settings.json as a platform preset.
PRESET='{"preset": "k1", "wizard_completed": false, "display": {"rotate": 270}}'

# Helper: build a PATH dir that mirrors all of /bin, /usr/bin, /usr/local/bin
# EXCEPT unzip — so extract_release() must fall through to the python zipfile
# extraction path. Every other command (df, awk, tar, gunzip, cp, mv, rm,
# python3, ...) stays available.
nounzip_path() {
    local b="$BATS_TEST_TMPDIR/nounzip"
    mkdir -p "$b"
    # One ln per directory: without -f it skips names already linked, so the
    # first directory holding a command wins, as on PATH.
    for d in /bin /usr/bin /usr/local/bin; do
        [ -d "$d" ] || continue
        ln -s "$d"/* "$b"/ 2>/dev/null || true
    done
    rm -f "$b/unzip"
    echo "$b"
}

# Helper: build a FLAT zip (no top-level helixscreen/ dir) containing a real
# ARM32 ELF at bin/helix-screen, stored 0644 to exercise the bin/ exec-forcing
# logic in _py_unzip_extract. Uses python's zipfile so no `zip` binary needed.
make_flat_zip_with_elf() {
    local zip=$1
    local elf="$BATS_TEST_TMPDIR/elf_staging/helix-screen"
    mkdir -p "$(dirname "$elf")"
    create_fake_arm32_elf "$elf"
    python3 - "$zip" "$elf" <<'PY'
import sys, zipfile
zipname, elfpath = sys.argv[1], sys.argv[2]
with open(elfpath, "rb") as fh:
    elf = fh.read()
z = zipfile.ZipFile(zipname, "w")
def add(name, data, mode):
    zi = zipfile.ZipInfo(name)
    zi.external_attr = (mode & 0o7777) << 16
    z.writestr(zi, data)
add("bin/helix-screen", elf, 0o644)          # stored NON-executable on purpose
add("config/settings.json", b"{}", 0o644)
# extract_release validates a full release tree (#970): bin/helix-screen +
# ui_xml/ + assets/ must all be present or it rejects the archive.
add("ui_xml/main.xml", b"<view/>", 0o644)
add("assets/placeholder.txt", b"x", 0o644)
z.close()
PY
}

# Helper: set up a fake existing installation
setup_existing_install() {
    mkdir -p "$INSTALL_DIR/bin"
    mkdir -p "$INSTALL_DIR/config"
    echo "old binary" > "$INSTALL_DIR/bin/helix-screen"
    echo '{"old": true}' > "$INSTALL_DIR/config/settings.json"
}

@test "extract_release: a fresh install lands the tree and marks the packaged preset deliberate" {
    local platform arch
    while read -r platform arch; do
        rm -rf "$INSTALL_DIR"
        stage_release "$arch"
        echo "$PRESET" > "$STAGING/config/settings.json"
        pack_release
        run extract_release "$platform"
        [ "$status" -eq 0 ] || fail "$platform: $output"
        [ -f "$INSTALL_DIR/bin/helix-screen" ] && [ ! -d "${INSTALL_DIR}.old" ] || fail "$platform: tree"
        [ "$(cat "$INSTALL_DIR/config/settings.json")" = "$PRESET" ] || fail "$platform: preset lost"
        [ -f "$INSTALL_DIR/config/.helix-fresh-install" ] || fail "$platform: no fresh marker"
        [ ! -d "$INSTALL_DIR/config/custom_images" ]
    done <<'EOF'
ad5m arm32
pi aarch64
EOF
}

@test "extract_release: an update keeps the user's settings and files and takes the new bundled ones" {
    setup_existing_install
    local conf="$INSTALL_DIR/config"
    mkdir -p "$conf/custom_images" "$conf/printer_database.d" "$conf/themes"
    echo img > "$conf/custom_images/my_printer.png"
    echo '{"custom": true}' > "$conf/printer_database.d/my_printer.json"
    echo theme > "$conf/themes/dark.json"
    echo '{"old_bundled": true}' > "$conf/printer_database.json"
    stage_release arm32
    echo "$PRESET" > "$STAGING/config/settings.json"
    echo '{"new_bundled": true}' > "$STAGING/config/printer_database.json"
    pack_release

    extract_release "ad5m"

    [ -f "$INSTALL_DIR/bin/helix-screen" ]
    [ -d "${INSTALL_DIR}.old" ]
    [ "$(cat "$conf/settings.json")" = '{"old": true}' ]
    grep -q img "$conf/custom_images/my_printer.png"
    grep -q '"custom"' "$conf/printer_database.d/my_printer.json"
    grep -q theme "$conf/themes/dark.json"
    grep -q '"new_bundled"' "$conf/printer_database.json"
    # A restored config is already versioned: marking it fresh would suppress
    # backup recovery on a later Moonraker clobber.
    [ ! -f "$conf/.helix-fresh-install" ]
}

# A tree without ui_xml/ leaves the device unable to find its data root (#970),
# so it is rejected before the existing install is touched.
@test "extract_release: a bad archive is refused, the old install intact, the extract dir gone" {
    local name platform arch omit says
    while read -r name platform arch omit says; do
        rm -rf "$INSTALL_DIR"
        setup_existing_install
        mkdir -p "$INSTALL_DIR/ui_xml" "$INSTALL_DIR/assets"
        touch "$INSTALL_DIR/ui_xml/sentinel" "$INSTALL_DIR/assets/sentinel"
        stage_release "$arch"
        rm -rf "${STAGING:?}/$omit"
        pack_release
        run extract_release "$platform"
        [ "$status" -ne 0 ] || fail "$name: accepted"
        [ "$says" = - ] || contains "$says" "$output"
        [ -f "$INSTALL_DIR/bin/helix-screen" ] && [ -f "$INSTALL_DIR/ui_xml/sentinel" ] &&
            [ -f "$INSTALL_DIR/assets/sentinel" ] && [ -f "$INSTALL_DIR/config/settings.json" ] ||
            fail "$name: old install damaged"
        [ ! -d "$TMP_DIR/extract" ] || fail "$name: extract dir left"
    done <<'EOF'
arm64-on-ad5m ad5m aarch64 none -
arm32-on-pi pi arm32 none -
no-binary ad5m arm32 bin -
no-ui_xml ad5m arm32 ui_xml ui_xml
no-assets ad5m arm32 assets incomplete
EOF
}

# --- cleanup_old_install ---

@test "cleanup_old_install: removes .old directory when config restored" {
    mkdir -p "$INSTALL_DIR/config"
    echo '{"user": true}' > "$INSTALL_DIR/config/settings.json"
    mkdir -p "${INSTALL_DIR}.old/bin"
    echo "old" > "${INSTALL_DIR}.old/bin/helix-screen"
    cleanup_old_install
    [ ! -d "${INSTALL_DIR}.old" ]
}

@test "cleanup_old_install: an empty INSTALL_DIR removes nothing from the working directory" {
    mkdir -p "$BATS_TEST_TMPDIR/cwd/.old"
    cd "$BATS_TEST_TMPDIR/cwd"
    INSTALL_DIR=""
    run cleanup_old_install
    [ "$status" -eq 0 ]
    [ -d "$BATS_TEST_TMPDIR/cwd/.old" ] || fail "removed ./.old"
}

@test "cleanup_old_install: keeps .old when config missing after upgrade" {
    mkdir -p "$INSTALL_DIR/config"
    # No settings.json — config restore failed
    mkdir -p "${INSTALL_DIR}.old/config"
    echo '{"user": true}' > "${INSTALL_DIR}.old/config/settings.json"
    INSTALL_BACKUP="${INSTALL_DIR}.old"
    _have_restore_candidate=true
    run cleanup_old_install
    # .old must be preserved as last-resort recovery
    [ -d "${INSTALL_DIR}.old" ]
    [ -f "${INSTALL_DIR}.old/config/settings.json" ]
    contains "keeping ${INSTALL_DIR}.old" "$output"
}

@test "cleanup_old_install: an old install that never had a config is not a lost config" {
    # An install dir holding only logs and a binary predates any settings.json,
    # so the update has nothing to carry across and nothing to warn about.
    mkdir -p "$INSTALL_DIR/bin" "$INSTALL_DIR/logs"
    echo "old binary" > "$INSTALL_DIR/bin/helix-screen"
    create_test_tarball "ad5m"
    extract_release "ad5m"
    [ ! -f "$INSTALL_DIR/config/settings.json" ]

    run cleanup_old_install
    [ "$status" -eq 0 ]
    lacks "Config not restored" "$output"
    [ ! -d "${INSTALL_DIR}.old" ]
}

@test "cleanup_old_install: the warning never names a backup that is not there" {
    mkdir -p "$INSTALL_DIR/config"
    INSTALL_BACKUP="${INSTALL_DIR}.old"
    _have_restore_candidate=true
    run cleanup_old_install
    contains "Config not restored" "$output"
    lacks ".old" "$output"
}

# --- Disk space pre-flight ---

@test "extract_release: too little space in TMP_DIR refuses and names TMP_DIR" {
    log_error() { echo "ERROR: $*"; }
    log_info()  { echo "INFO: $*"; }
    create_test_tarball "ad5m"
    mock_command_script "df" '
echo "Filesystem  1K-blocks  Used Available Use% Mounted on"
echo "tmpfs       51200     48640  2560       95% /tmp"
'
    run extract_release "ad5m"
    [ "$status" -ne 0 ]
    contains "Not enough space" "$output"
    contains "TMP_DIR=" "$output"
}

# A release tarball shipping two themes under assets/config/sounds.
create_sounds_tarball() {
    stage_release arm32
    mkdir -p "$STAGING/assets/config/sounds"
    echo '{"name":"default"}' > "$STAGING/assets/config/sounds/default.json"
    echo '{"name":"newer"}' > "$STAGING/assets/config/sounds/newer.json"
    pack_release
}

@test "extract_release: only themes an old-layout release shipped leave config/sounds" {
    local layout kept
    while read -r layout kept; do
        rm -rf "$INSTALL_DIR"
        setup_existing_install
        mkdir -p "$INSTALL_DIR/config/sounds"
        # An old-layout install has no assets/config/sounds: its default.json
        # is the release's own copy. In the current layout it is the user's
        # override of a shipped name.
        [ "$layout" = old ] || { mkdir -p "$INSTALL_DIR/assets/config/sounds"
            echo '{"name":"default"}' > "$INSTALL_DIR/assets/config/sounds/default.json"; }
        echo '{"name":"mine"}' > "$INSTALL_DIR/config/sounds/mine.json"
        echo '{"name":"default","user":true}' > "$INSTALL_DIR/config/sounds/default.json"
        # A name no old release shipped is the user's, whatever this one ships.
        echo '{"name":"newer","user":true}' > "$INSTALL_DIR/config/sounds/newer.json"
        create_sounds_tarball
        extract_release "ad5m"
        grep -q '"mine"' "$INSTALL_DIR/config/sounds/mine.json" || fail "$layout: mine lost"
        grep -q '"user":true' "$INSTALL_DIR/config/sounds/newer.json" || fail "$layout: newer lost"
        if [ "$kept" = kept ]; then
            grep -q '"user":true' "$INSTALL_DIR/config/sounds/default.json" || fail "$layout: override lost"
        else
            [ ! -e "$INSTALL_DIR/config/sounds/default.json" ] || fail "$layout: shipped copy shadows"
        fi
    done <<'EOF'
old removed
current kept
EOF
}

@test "extract_release: an install dir holding only logs keeps the preset and the fresh marker" {
    mkdir -p "$INSTALL_DIR/logs" "$INSTALL_DIR/cache"
    echo "boot log" > "$INSTALL_DIR/logs/helix.log"
    stage_release arm32
    echo "$PRESET" > "$STAGING/config/settings.json"
    pack_release

    run extract_release "ad5m"
    [ "$status" -eq 0 ]
    [ "$(cat "$INSTALL_DIR/config/settings.json")" = "$PRESET" ]
    # Tells Config::init() the packaged config is here on purpose, not because
    # Moonraker's type:web rmtree() wiped the user's copy.
    [ -f "$INSTALL_DIR/config/.helix-fresh-install" ]
}

# --- Legacy config migration ---

@test "extract_release: preserves legacy config location" {
    mkdir -p "$INSTALL_DIR/bin"
    echo "old" > "$INSTALL_DIR/bin/helix-screen"
    echo '{"legacy": true}' > "$INSTALL_DIR/settings.json"

    create_test_tarball "ad5m"
    extract_release "ad5m"
    # Config should be migrated to new location
    [ -f "$INSTALL_DIR/config/settings.json" ]
    grep -q '"legacy"' "$INSTALL_DIR/config/settings.json"
}

# --- Zip extraction via python fallback when unzip absent ---

@test "extract_release: uses python zip fallback when unzip is absent" {
    command -v python3 >/dev/null 2>&1 || skip "python3 not available"

    log_error()   { echo "ERROR: $*"; }
    log_info()    { echo "INFO: $*"; }
    log_success() { echo "OK: $*"; }
    log_warn()    { echo "WARN: $*"; }

    make_flat_zip_with_elf "$TMP_DIR/helixscreen.zip"

    # Run extract_release with unzip hidden from PATH; the zip branch must fall
    # through to _py_unzip_extract. Re-source modules inside the subshell so the
    # restricted PATH (no unzip) is what they observe.
    run env PATH="$(nounzip_path)" /bin/bash -c "
        source tests/shell/helpers.bash
        log_error()   { echo \"ERROR: \$*\"; }
        log_info()    { echo \"INFO: \$*\"; }
        log_success() { echo \"OK: \$*\"; }
        log_warn()    { echo \"WARN: \$*\"; }
        unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_RELEASE_SOURCED _PY_BIN _PY_PROBED
        source scripts/lib/installer/common.sh
        source scripts/lib/installer/host_profile.sh
        _has_no_new_privs() { return 1; }
        source scripts/lib/installer/release.sh
        export TMP_DIR='$TMP_DIR'
        export INSTALL_DIR='$INSTALL_DIR'
        export SUDO=''
        export _ARCHIVE_FORMAT=zip
        extract_release ad5m
    "
    [ "$status" -eq 0 ]
    [ -f "$INSTALL_DIR/bin/helix-screen" ]
    [ -x "$INSTALL_DIR/bin/helix-screen" ]
}

# --- Mod-host payload update preserves the operator's helixscreen.env ---
#
# On a mod-managed host the env file is the rig's own runtime configuration
# (HELIX_CONFIG_DIR, HELIX_REMOTE_CONTROL, log routing the mod's bootstrap
# depends on). A payload update must keep it byte-identical and land the
# incoming archive's copy beside it as helixscreen.env.new, so new template
# keys are visible without ever swapping the file under the running rig.
#
# The fixture env carries an uncommented HELIX_LOG_LEVEL=info on purpose: the
# one-time migration in Phase 6 rewrites exactly that line, so byte-identity
# is only provable with the migration's input present.

# Tarball for an ad5x payload update: MIPS binary (ad5x validates mipsel) and
# the archive's own config/helixscreen.env carrying the bundled default.
create_ad5x_payload_tarball() {
    stage_release mips
    printf '# Bundled default\nHELIX_LOG_LEVEL=info\n' > "$STAGING/config/helixscreen.env"
    pack_release
}

# Sandbox that looks like a probed Forge-X rig: mod tree with the marker, and
# INSTALL_DIR at the mod's payload root.
setup_mod_host() {
    MOD_ROOT="$BATS_TEST_TMPDIR/usr/data/config/mod"
    INSTALL_DIR="$BATS_TEST_TMPDIR/usr/data/config/mod_data/helixscreen"
    mkdir -p "$MOD_ROOT/.shell" "$INSTALL_DIR/config"
    touch "$MOD_ROOT/.shell/platform.sh"
    HOST_MOD_ROOT="$MOD_ROOT"
    HOST_MOD_CHROOT="$BATS_TEST_TMPDIR/usr/data/.mod/.forge-x"
    HOST_SERVICE_MECHANISM="mod-managed"
    # The payload-update contract: the mod-owned guard stands down for it.
    HELIX_MOD_PAYLOAD=1
    printf 'HELIX_CONFIG_DIR=/opt/config/mod_data/helixscreen/config\nHELIX_LOG_LEVEL=info\n' \
        > "$INSTALL_DIR/config/helixscreen.env"
    cp "$INSTALL_DIR/config/helixscreen.env" "$BATS_TEST_TMPDIR/env.original"
}

@test "extract_release: mod-host payload update keeps helixscreen.env byte-identical" {
    setup_mod_host
    create_ad5x_payload_tarball

    extract_release "ad5x"

    # The operator's env survives untouched — including the LOG_LEVEL line the
    # generic migration would rewrite.
    cmp -s "$BATS_TEST_TMPDIR/env.original" "$INSTALL_DIR/config/helixscreen.env" \
        || fail "helixscreen.env was modified by the payload update"
    grep -q '^HELIX_LOG_LEVEL=info$' "$INSTALL_DIR/config/helixscreen.env" \
        || fail "the LOG_LEVEL migration fired on a preserved payload env"
    # The incoming copy lands beside it, so new template keys stay visible.
    [ -f "$INSTALL_DIR/config/helixscreen.env.new" ]
    grep -q '# Bundled default' "$INSTALL_DIR/config/helixscreen.env.new"
}

@test "extract_release: fresh mod-host payload install deploys the bundled env" {
    # No existing payload: nothing to preserve, the archive's env deploys as
    # the payload's own file, and no .new file appears.
    setup_mod_host
    rm -rf "$INSTALL_DIR"
    mkdir -p "$INSTALL_DIR"
    create_ad5x_payload_tarball

    extract_release "ad5x"

    grep -q '# Bundled default' "$INSTALL_DIR/config/helixscreen.env"
    [ ! -f "$INSTALL_DIR/config/helixscreen.env.new" ]
}

@test "extract_release: plain-host update keeps the backup/restore env flow" {
    # Control: only mod-managed hosts get the .new contract. Everyone else
    # keeps the long-standing behavior — the bundled default is replaced by
    # the user's backup, then the one-time LOG_LEVEL migration applies to it.
    # The tarball here carries a bundled env (like the payload one) so the
    # overwrite, not an absent file, is what the assertions read.
    HOST_SERVICE_MECHANISM="systemd"
    mkdir -p "$INSTALL_DIR/config"
    printf 'HELIX_CONFIG_DIR=/opt/config/mod_data/helixscreen/config\nHELIX_LOG_LEVEL=info\n' \
        > "$INSTALL_DIR/config/helixscreen.env"
    create_ad5x_payload_tarball

    extract_release "ad5x"

    [ ! -f "$INSTALL_DIR/config/helixscreen.env.new" ]
    grep -q '^HELIX_CONFIG_DIR=/opt/config/mod_data/helixscreen/config$' \
        "$INSTALL_DIR/config/helixscreen.env"
    grep -q '^#HELIX_LOG_LEVEL=info' "$INSTALL_DIR/config/helixscreen.env"
}
