#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Protection for the user-writable config DIRECTORIES (#1164).
#
# A Mainsail one-click update makes Moonraker shutil.rmtree() the whole install
# dir before extracting the new ZIP. Anything that is a real directory under
# INSTALL_DIR/config/ is therefore destroyed — which is how users permanently
# lost config/custom_images/, their themes, and config/printer_database.d/.
#
# The fix extends the existing per-file symlink scheme to directories, because
# rmtree UNLINKS a symlink it meets as a child entry instead of descending
# through it. "rmtree unlinks a symlinked directory" is the load-bearing
# assumption of the whole design.
#
# Covers both halves of the mechanism:
#   setup_config_symlink()      scripts/lib/installer/platform.sh   (installer)
#   restore_config_symlinks()   config/restore-user-config.sh        (post-update)

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    KLIPPER_USER=""
    KLIPPER_HOME=""
    INIT_SCRIPT_DEST=""
    PREVIOUS_UI_SCRIPT=""
    AD5M_FIRMWARE=""
    K1_FIRMWARE=""
    INSTALL_DIR="/opt/helixscreen"
    TMP_DIR="/tmp/helixscreen-install"
    _USER_INSTALL_DIR=""
    SUDO=""

    unset _HELIX_PLATFORM_SOURCED _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    # common.sh defines the real log_* (stderr + ANSI). Restore the silent stubs.
    load helpers
}

# Lay out a Pi-shaped tree. Sets KLIPPER_HOME / INSTALL_DIR / PD_HELIX.
mk_tree() {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/pi"
    INSTALL_DIR="$BATS_TEST_TMPDIR/helixscreen"
    PD_HELIX="$KLIPPER_HOME/printer_data/config/helixscreen"
    mkdir -p "$KLIPPER_HOME/printer_data/config"
    mkdir -p "$INSTALL_DIR/config"
}

# Contents of a freshly extracted release ZIP's config/ directory.
extract_release_zip() {
    mkdir -p "$INSTALL_DIR/config/themes"
    mkdir -p "$INSTALL_DIR/config/printer_database.d"
    mkdir -p "$INSTALL_DIR/config/custom_images"
    echo '{"name":"helixscreen"}' > "$INSTALL_DIR/config/themes/helixscreen.json"
    echo '{"name":"nord"}'        > "$INSTALL_DIR/config/themes/nord.json"
    echo '# extensions'           > "$INSTALL_DIR/config/printer_database.d/README.md"
    echo '{}'                     > "$INSTALL_DIR/config/settings.json"
}

# setup_config_symlink — fresh install

@test "fresh install links every user directory and seeds every state file, none dangling" {
    mk_tree
    extract_release_zip
    rmdir "$INSTALL_DIR/config/custom_images"   # a release may ship nothing for it

    run setup_config_symlink
    [ "$status" -eq 0 ]

    local d name seed
    for d in custom_images themes printer_database.d; do
        [ "$(readlink "$INSTALL_DIR/config/$d")" = "$PD_HELIX/$d" ] &&
            [ -d "$PD_HELIX/$d" ] && [ ! -L "$PD_HELIX/$d" ] || fail "directory $d"
    done
    [ -f "$PD_HELIX/themes/helixscreen.json" ]
    [ -f "$PD_HELIX/printer_database.d/README.md" ]
    grep -q '"nord"' "$INSTALL_DIR/config/themes/nord.json"
    # The app writes these only after install: without a seed there is nothing
    # to link, and the next rmtree takes the real file.
    while read -r name seed; do
        [ -L "$INSTALL_DIR/config/$name" ] && [ "$(cat "$PD_HELIX/$name")" = "$seed" ] ||
            fail "state file $name"
    done <<'EOF'
crash_history.json []
user_filaments.json []
pending_remap.json {}
EOF
    [ ! -e "$INSTALL_DIR/config/tool_spools.json" ]
    [ ! -e "$INSTALL_DIR/config/.disabled_services" ]
}

@test "migration moves every existing file out of the install dir, and a re-run keeps it" {
    mk_tree
    local files="custom_images/voron.png custom_images/vendor/sub/deep.png themes/my-theme.json
        printer_database.d/my-printer.json printer_database.d/.local-overrides.json
        crash_history.json user_filaments.json pending_remap.json" f d
    for f in $files; do
        mkdir -p "$(dirname "$INSTALL_DIR/config/$f")"
        echo "user $f" > "$INSTALL_DIR/config/$f"
    done

    run setup_config_symlink
    [ "$status" -eq 0 ]
    run setup_config_symlink
    [ "$status" -eq 0 ]

    for f in $files; do
        [ "$(cat "$PD_HELIX/$f")" = "user $f" ] || fail "lost $f"
        [ "$(cat "$INSTALL_DIR/config/$f")" = "user $f" ] || fail "unreadable at its old path: $f"
    done
    for d in custom_images themes printer_database.d crash_history.json user_filaments.json pending_remap.json; do
        [ "$(readlink "$INSTALL_DIR/config/$d")" = "$PD_HELIX/$d" ] || fail "not linked: $d"
    done
    [ "$(find "$PD_HELIX/custom_images" -name voron.png | wc -l)" -eq 1 ]
}

@test "migration never overwrites a file the user already has in printer_data" {
    mk_tree
    mkdir -p "$PD_HELIX/themes"
    echo "USER EDIT" > "$PD_HELIX/themes/nord.json"
    mkdir -p "$INSTALL_DIR/config/themes"
    echo "SHIPPED"   > "$INSTALL_DIR/config/themes/nord.json"
    echo "SHIPPED2"  > "$INSTALL_DIR/config/themes/helixscreen.json"

    run setup_config_symlink
    [ "$status" -eq 0 ]

    [ "$(cat "$PD_HELIX/themes/nord.json")" = "USER EDIT" ]
    # ...while a file the user does NOT have is still folded in.
    [ "$(cat "$PD_HELIX/themes/helixscreen.json")" = "SHIPPED2" ]
}

@test "a re-run repairs a vanished target and repoints a stale link" {
    mk_tree
    mkdir -p "$PD_HELIX"
    ln -s "$PD_HELIX/themes" "$INSTALL_DIR/config/themes"
    ln -s "/old/install/config/custom_images" "$INSTALL_DIR/config/custom_images"

    run setup_config_symlink
    [ "$status" -eq 0 ]

    local d
    for d in themes custom_images; do
        [ "$(readlink "$INSTALL_DIR/config/$d")" = "$PD_HELIX/$d" ] && [ -d "$INSTALL_DIR/config/$d" ] ||
            fail "not repaired: $d"
    done
}

@test "a plain file where a directory is expected is left alone" {
    mk_tree
    echo "not a directory" > "$INSTALL_DIR/config/themes"

    run setup_config_symlink
    [ "$status" -eq 0 ]

    [ -f "$INSTALL_DIR/config/themes" ]
    [ ! -L "$INSTALL_DIR/config/themes" ]
    [ "$(cat "$INSTALL_DIR/config/themes")" = "not a directory" ]
}

# setup_config_symlink — failure must never destroy data

@test "keeps the real directory when printer_data cannot be written" {
    [ "$(id -u)" -ne 0 ] || skip "running as root ignores the read-only mode"
    mk_tree
    mkdir -p "$INSTALL_DIR/config/custom_images"
    echo "IRREPLACEABLE" > "$INSTALL_DIR/config/custom_images/photo.png"

    mkdir -p "$PD_HELIX"
    chmod 555 "$PD_HELIX"

    run setup_config_symlink
    status_saved="$status"
    chmod 755 "$PD_HELIX"
    [ "$status_saved" -eq 0 ]

    # The original is still there and still readable, exactly as before the
    # install ran, which is strictly better than a half-migrated delete.
    [ -d "$INSTALL_DIR/config/custom_images" ]
    [ ! -L "$INSTALL_DIR/config/custom_images" ]
    [ "$(cat "$INSTALL_DIR/config/custom_images/photo.png")" = "IRREPLACEABLE" ]
}

@test "_safe_remove_migrated_config_dir refuses when a file did not reach printer_data" {
    mk_tree
    mkdir -p "$INSTALL_DIR/config/custom_images" "$PD_HELIX/custom_images"
    echo "A" > "$INSTALL_DIR/config/custom_images/a.png"
    echo "B" > "$INSTALL_DIR/config/custom_images/b.png"
    echo "A" > "$PD_HELIX/custom_images/a.png"          # b.png never copied

    run _safe_remove_migrated_config_dir "$INSTALL_DIR/config" custom_images "$PD_HELIX/custom_images"
    [ "$status" -ne 0 ]
    [ -f "$INSTALL_DIR/config/custom_images/b.png" ]
}

@test "_safe_remove_migrated_config_dir refuses unmanaged, outside-config, relative and traversing paths" {
    mk_tree
    local parent name
    for name in config/klipper_includes assets/themes; do
        mkdir -p "$INSTALL_DIR/$name" "$PD_HELIX/${name#*/}"
        echo X > "$INSTALL_DIR/$name/f"
        echo X > "$PD_HELIX/${name#*/}/f"
    done
    while read -r parent name; do
        run _safe_remove_migrated_config_dir "$parent" "$name" "$PD_HELIX/$name"
        [ "$status" -ne 0 ] || fail "removed $parent $name"
    done <<EOF
$INSTALL_DIR/config klipper_includes
$INSTALL_DIR/assets themes
relative/config themes
$INSTALL_DIR/../config themes
EOF
    [ -f "$INSTALL_DIR/config/klipper_includes/f" ]
    [ -f "$INSTALL_DIR/assets/themes/f" ]
}

@test "_safe_remove_migrated_config_dir refuses when the directory walk comes back empty" {
    # The walk decides whether everything was copied. On a stripped BusyBox a
    # missing find feature would report nothing — which must read as "I don't
    # know", never as "nothing left to copy, safe to delete".
    mk_tree
    mkdir -p "$INSTALL_DIR/config/custom_images" "$PD_HELIX/custom_images"
    echo "ONLY COPY" > "$INSTALL_DIR/config/custom_images/photo.png"
    mock_command_script find 'exit 1'

    run _safe_remove_migrated_config_dir "$INSTALL_DIR/config" custom_images "$PD_HELIX/custom_images"
    [ "$status" -ne 0 ]
    [ "$(cat "$INSTALL_DIR/config/custom_images/photo.png")" = "ONLY COPY" ]
}

# remove_config_symlink (uninstall)

@test "uninstall unlinks the directory and file symlinks and leaves the data in printer_data" {
    mk_tree
    mkdir -p "$INSTALL_DIR/config/custom_images"
    echo "PHOTO" > "$INSTALL_DIR/config/custom_images/p.png"
    echo '{}' > "$INSTALL_DIR/config/settings.json"
    setup_config_symlink

    run remove_config_symlink
    [ "$status" -eq 0 ]

    [ ! -L "$INSTALL_DIR/config/custom_images" ]
    [ ! -L "$INSTALL_DIR/config/settings.json" ]
    [ "$(cat "$PD_HELIX/custom_images/p.png")" = "PHOTO" ]
    [ -f "$PD_HELIX/settings.json" ]
}

# restore_config_symlinks — the real function from refresh-service-units.sh

# Load the real function bodies from the shipped restore script, defined
# without running them. Nothing is retyped here: a change to the shipped logic
# is a change to what runs.
load_restore_functions() {
    # shellcheck disable=SC1090
    HELIX_RESTORE_LIB_ONLY=1 . "$WORKTREE_ROOT/config/restore-user-config.sh"
    grep -q 'restore_config_symlinks()' "$WORKTREE_ROOT/config/restore-user-config.sh"

    # Discovery scans absolute system paths; point it at the test tree instead.
    eval "discover_pd_helix() { printf '%s' '$1'; }"
}

# Installed and migrated, Moonraker rmtree()s the install dir, the new ZIP
# extracts, refresh-service-units restores. Twice.
@test "moonraker wipe then restore leaves every user file intact, again and again" {
    command -v python3 >/dev/null 2>&1 || skip "python3 not available"
    mk_tree
    local files="custom_images/mine.png printer_database.d/mine.json themes/my-theme.json
        crash_history.json settings.json" f d round
    for f in $files; do
        mkdir -p "$(dirname "$INSTALL_DIR/config/$f")"
        echo "user $f" > "$INSTALL_DIR/config/$f"
    done
    setup_config_symlink

    IDIR="$INSTALL_DIR"
    USER_VAL="pi"
    load_restore_functions "$PD_HELIX"

    for round in 1 2; do
        python3 -c "import shutil,sys; shutil.rmtree(sys.argv[1])" "$INSTALL_DIR"
        extract_release_zip
        run restore_config_symlinks
        [ "$status" -eq 0 ]
        for f in $files; do
            [ "$(cat "$INSTALL_DIR/config/$f")" = "user $f" ] || fail "wipe $round lost $f"
        done
        for d in custom_images themes printer_database.d; do
            [ -L "$INSTALL_DIR/config/$d" ] || fail "wipe $round: $d not linked"
        done
    done
}

@test "restore folds in a newly shipped theme and keeps the user-edited one" {
    mk_tree
    mkdir -p "$PD_HELIX/themes" "$INSTALL_DIR/config/themes"
    echo '{"edited":true}' > "$PD_HELIX/themes/nord.json"
    echo '{"shipped":true}' > "$INSTALL_DIR/config/themes/nord.json"
    echo '{"new":true}' > "$INSTALL_DIR/config/themes/brand-new.json"

    IDIR="$INSTALL_DIR"
    USER_VAL="pi"
    load_restore_functions "$PD_HELIX"

    run restore_config_symlinks
    [ "$status" -eq 0 ]

    [ -L "$INSTALL_DIR/config/themes" ]
    [ "$(cat "$PD_HELIX/themes/brand-new.json")" = '{"new":true}' ]
    [ "$(cat "$INSTALL_DIR/config/themes/nord.json")" = '{"edited":true}' ]
}

@test "restore keeps the shipped directory when nothing can be written to printer_data" {
    [ "$(id -u)" -ne 0 ] || skip "running as root ignores the read-only mode"
    mk_tree
    mkdir -p "$PD_HELIX"
    extract_release_zip
    chmod 555 "$PD_HELIX"

    IDIR="$INSTALL_DIR"
    USER_VAL="pi"
    load_restore_functions "$PD_HELIX"

    run restore_config_symlinks
    status_saved="$status"
    chmod 755 "$PD_HELIX"
    [ "$status_saved" -eq 0 ]

    [ -d "$INSTALL_DIR/config/themes" ]
    [ ! -L "$INSTALL_DIR/config/themes" ]
    [ -f "$INSTALL_DIR/config/themes/nord.json" ]
}

@test "restore refuses to delete under an install path that is not a helixscreen config dir" {
    # install_config_path_ok is the only guard on the rm -rf; a refusal must
    # leave the directory (and its contents) alone.
    mk_tree
    IDIR="$BATS_TEST_TMPDIR/printer_data"
    mkdir -p "$IDIR/config/themes"
    echo "USER MACRO" > "$IDIR/config/themes/keep.cfg"
    mkdir -p "$PD_HELIX"

    USER_VAL="pi"
    load_restore_functions "$PD_HELIX"

    run restore_config_symlinks
    [ "$status" -eq 0 ]

    [ -d "$IDIR/config/themes" ]
    [ ! -L "$IDIR/config/themes" ]
    [ "$(cat "$IDIR/config/themes/keep.cfg")" = "USER MACRO" ]
}

# The two lists must not drift apart

@test "installer and refresh script agree on the directory and file lists" {
    local list from_platform
    for list in HELIX_USER_CONFIG_DIRS HELIX_USER_CONFIG_FILES; do
        from_platform=$(grep -m1 "^$list=" "$WORKTREE_ROOT/scripts/lib/installer/platform.sh" || true)
        [ -n "$from_platform" ] || fail "no $list in platform.sh"
        [ "$from_platform" = "$(grep -m1 "^$list=" "$WORKTREE_ROOT/config/restore-user-config.sh")" ] ||
            fail "$list differs"
    done
}
