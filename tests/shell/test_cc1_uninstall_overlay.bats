#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The COSMOS uninstall against a fake /etc overlay. COSMOS mounts /etc as an
# overlay: the image's squashfs /etc below, /data/overlay-etc/upper above. The
# fake keeps both layers as plain directories and runs the uninstall's COSMOS
# block with /etc/init.d pointed at the upper layer, which is where every write
# through /etc lands for a name the lower layer lacks. What the system sees
# for a name is the upper layer's file when there is one, else the lower's.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

WRAPPER='#!/bin/sh
# HELIXSCREEN_WRAPPER (do not remove this marker — used for idempotency)
exec /etc/init.d/helixscreen "$@"'

# The file the system sees at /etc/init.d/$1, or nothing.
_visible() {
    if [ -e "$UPPER/init.d/$1" ]; then
        cat "$UPPER/init.d/$1"
    elif [ -e "$LOWER/init.d/$1" ]; then
        cat "$LOWER/init.d/$1"
    fi
}

# Installed state: the wrapper in the upper layer, the backup beside it.
_wrap() {
    printf '%s\n' "$WRAPPER" > "$UPPER/init.d/$1"
    chmod +x "$UPPER/init.d/$1"
    if [ -n "${2:-}" ]; then
        printf '#!/bin/sh\n# %s\n' "$2" > "$UPPER/init.d/$1.helix-bak"
        chmod +x "$UPPER/init.d/$1.helix-bak"
    fi
}

# The image's own script in the lower layer.
_image_ships() {
    printf '#!/bin/sh\n# %s\nexport CONFIG_FILE=/etc/%s.cfg\n' "$2" "$1" > "$LOWER/init.d/$1"
    chmod +x "$LOWER/init.d/$1"
}

# The /etc overlay line as COSMOS mounts it.
# Args: $1 = lowerdir (default /etc)
_etc_overlay_line() {
    printf '%s /etc overlay rw,relatime,lowerdir=%s,upperdir=%s,workdir=%s/work,index=off 0 0\n' \
        "$UPPER" "${1:-/etc}" "$UPPER" "$OVL"
}

# The image's /etc exposed at $OVL/lower is a mount of its own.
_mounts_cosmos() {
    printf '/dev/root / squashfs ro,relatime 0 0\n' > "$MOUNTS"
    printf '/dev/root %s squashfs ro,relatime 0 0\n' "$LOWER" >> "$MOUNTS"
    _etc_overlay_line >> "$MOUNTS"
}

# The fallback bind of / is refused, as it is for a non-root run.
_no_root_bind() {
    mount() { return 1; }
}

setup() {
    load helpers
    install_gnu_sed_shim

    log_info() { echo "INFO: $*"; }
    log_warn() { echo "WARN: $*"; }
    log_success() { echo "OK: $*"; }
    export -f log_info log_warn log_success

    OVL="$BATS_TEST_TMPDIR/overlay-etc"
    UPPER="$OVL/upper"
    LOWER="$OVL/lower"
    MOUNTS="$BATS_TEST_TMPDIR/mounts"
    DROP_CACHES="$BATS_TEST_TMPDIR/drop_caches"
    MOCK_BIN="$BATS_TEST_TMPDIR/usr/bin"
    mkdir -p "$UPPER/init.d" "$UPPER/klipper/config" "$LOWER/init.d" "$MOCK_BIN"
    touch "$MOCK_BIN/update-cosmos"
    chmod +x "$MOCK_BIN/update-cosmos"
    _mounts_cosmos

    awk '
        /^    # COSMOS \(Centauri Carbon\)/ { capture=1 }
        capture { print }
        capture && /^    fi$/ && ++blocks==1 { exit }
    ' "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh" > "$BATS_TEST_TMPDIR/cosmos_restore.sh"
    sed -i \
        -e "s|/etc/init.d|$UPPER/init.d|g" \
        -e "s|/etc/klipper|$UPPER/klipper|g" \
        -e "s|/usr/bin/update-cosmos|$MOCK_BIN/update-cosmos|g" \
        -e "s|/proc/mounts|$MOUNTS|g" \
        -e "s|/proc/sys/vm/drop_caches|$DROP_CACHES|g" \
        "$BATS_TEST_TMPDIR/cosmos_restore.sh"
    ! grep -qE '(^|[^A-Za-z0-9_.-])/etc/init\.d' "$BATS_TEST_TMPDIR/cosmos_restore.sh"
    ! grep -qE '(^|[^A-Za-z0-9_.-])/proc/' "$BATS_TEST_TMPDIR/cosmos_restore.sh"

    # shellcheck disable=SC1091
    . "$WORKTREE_ROOT/scripts/lib/installer/requirements.sh"
    # shellcheck disable=SC1091
    . "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh"

    cosmos_restore() {
        local restored_ui="" restore_warned="" restored_ui_started=""
        # shellcheck disable=SC1091
        . "$BATS_TEST_TMPDIR/cosmos_restore.sh"
        echo "RESTORED_UI=$restored_ui"
        echo "WARNED=$restore_warned"
        echo "STARTED=$restored_ui_started"
    }
}

@test "cc1 overlay uninstall: the image's newer script shows through, not the stale backup" {
    _image_ships grumpyscreen "image grumpyscreen, current"
    _wrap grumpyscreen "old grumpyscreen from the first install"
    lower_before=$(cksum "$LOWER/init.d/grumpyscreen")

    run cosmos_restore
    [ "$status" -eq 0 ]

    _visible grumpyscreen | grep -q "image grumpyscreen, current"
    [ ! -e "$UPPER/init.d/grumpyscreen" ]
    [ ! -e "$UPPER/init.d/grumpyscreen.helix-bak" ]
    [ "$(cksum "$LOWER/init.d/grumpyscreen")" = "$lower_before" ]
    [ "$(cat "$DROP_CACHES")" = "2" ]
}

@test "cc1 overlay uninstall: a sibling the image lacks gets its backup back" {
    _image_ships grumpyscreen "image grumpyscreen, current"
    _wrap guppyscreen "original guppyscreen"

    run cosmos_restore
    [ "$status" -eq 0 ]

    _visible guppyscreen | grep -q "original guppyscreen"
    [ ! -e "$UPPER/init.d/guppyscreen.helix-bak" ]
    [ ! -e "$LOWER/init.d/guppyscreen" ]
}

@test "cc1 overlay uninstall: a wrapper with no image script and no backup is removed" {
    _image_ships grumpyscreen "image grumpyscreen, current"
    _wrap atomscreen

    run cosmos_restore
    [ "$status" -eq 0 ]

    [ -z "$(_visible atomscreen)" ]
    [ ! -e "$UPPER/init.d/atomscreen" ]
}

@test "cc1 overlay uninstall: with /etc not an overlay, restores backups without a warning" {
    printf '/dev/root / squashfs ro,relatime 0 0\n' > "$MOUNTS"
    _image_ships grumpyscreen "image grumpyscreen, current"
    _wrap grumpyscreen "old grumpyscreen from the first install"

    run cosmos_restore
    [ "$status" -eq 0 ]

    lacks "WARN:" "$output"
    grep -q "old grumpyscreen from the first install" "$UPPER/init.d/grumpyscreen"
    [ ! -e "$UPPER/init.d/grumpyscreen.helix-bak" ]
    [ ! -e "$DROP_CACHES" ]
}

# Run the COSMOS block the way both removal doors run it: sourced by a shell
# with errexit on, not inside bats `run`, which turns errexit off.
# Args: $1.. = the shell command (bash, busybox sh, ...)
_cosmos_restore_errexit() {
    "$@" -ec '
        log_info() { echo "INFO: $*"; }
        log_warn() { echo "WARN: $*"; }
        log_success() { echo "OK: $*"; }
        . "$1/scripts/lib/installer/requirements.sh"
        . "$1/scripts/lib/installer/uninstall.sh"
        restored_ui=""
        . "$2"
        echo "BLOCK COMPLETED"
    ' cosmos "$WORKTREE_ROOT" "$BATS_TEST_TMPDIR/cosmos_restore.sh" 2>&1
}

# A lower layer that is not the root's /etc cannot be read for what the image ships.
@test "cc1 overlay uninstall: an unreadable lower layer falls back under errexit in every shell" {
    sed -i 's|lowerdir=/etc|lowerdir=/media/etc|' "$MOUNTS"
    _image_ships grumpyscreen "image grumpyscreen, current"
    _wrap grumpyscreen "old grumpyscreen from the first install"

    for sh in bash "busybox sh"; do
        command -v "${sh%% *}" >/dev/null || continue
        _wrap grumpyscreen "old grumpyscreen from the first install"
        # shellcheck disable=SC2086  # the shell command splits on purpose
        out=$(_cosmos_restore_errexit $sh) || { echo "$sh: $out"; false; }
        contains "BLOCK COMPLETED" "$out"
        contains "WARN: Cannot read the /etc overlay layers" "$out"
        grep -q "old grumpyscreen from the first install" "$UPPER/init.d/grumpyscreen"
    done
}

@test "cc1 overlay uninstall: a backup that differs from the image's script is kept aside, not deleted" {
    _image_ships grumpyscreen "image grumpyscreen, current"
    _wrap grumpyscreen "the user's own grumpyscreen edit"

    run cosmos_restore
    [ "$status" -eq 0 ]

    _visible grumpyscreen | grep -q "image grumpyscreen, current"
    grep -q "the user's own grumpyscreen edit" "$UPPER/init.d/grumpyscreen.helix-orig"
    [ ! -x "$UPPER/init.d/grumpyscreen.helix-orig" ]
    [ ! -e "$UPPER/init.d/grumpyscreen.helix-bak" ]
    contains "grumpyscreen.helix-orig" "$output"
}

@test "cc1 overlay uninstall: a second kept backup never overwrites the first" {
    _image_ships grumpyscreen "image grumpyscreen, current"
    _wrap grumpyscreen "a later stock grumpyscreen"
    printf 'the user'"'"'s own grumpyscreen edit\n' > "$UPPER/init.d/grumpyscreen.helix-orig"

    run cosmos_restore
    [ "$status" -eq 0 ]

    grep -q "the user's own grumpyscreen edit" "$UPPER/init.d/grumpyscreen.helix-orig"
    grep -q "a later stock grumpyscreen" "$UPPER/init.d/grumpyscreen.helix-orig.1"
    [ ! -x "$UPPER/init.d/grumpyscreen.helix-orig.1" ]
    contains "grumpyscreen.helix-orig.1" "$output"
}

@test "cc1 overlay uninstall: a backup identical to the image's script is dropped" {
    _image_ships grumpyscreen "image grumpyscreen, current"
    _wrap grumpyscreen
    cp -p "$LOWER/init.d/grumpyscreen" "$UPPER/init.d/grumpyscreen.helix-bak"

    run cosmos_restore
    [ "$status" -eq 0 ]

    _visible grumpyscreen | grep -q "image grumpyscreen, current"
    [ ! -e "$UPPER/init.d/grumpyscreen.helix-bak" ]
    [ ! -e "$UPPER/init.d/grumpyscreen.helix-orig" ]
}

# A $SUDO that logs each command and reports the upper wrapper's removal as
# done without doing it: what /etc shows when an overlay dentry stays pinned.
_sudo_pinned_wrapper() {
    echo "$*" >> "$BATS_TEST_TMPDIR/sudo.log"
    if [ "$1" = rm ] && [ "$3" = "$UPPER/init.d/grumpyscreen" ]; then
        return 0
    fi
    "$@"
}

@test "cc1 overlay uninstall: a wrapper still visible after the cache drop is not started and asks for a reboot" {
    _image_ships grumpyscreen "image grumpyscreen, current"
    _wrap grumpyscreen "image grumpyscreen, current"
    SUDO=_sudo_pinned_wrapper

    run cosmos_restore
    [ "$status" -eq 0 ]

    [ "$(cat "$DROP_CACHES")" = "2" ]
    contains "WARN:" "$output"
    contains "reboot" "$output"
    refute grep -q "grumpyscreen start" "$BATS_TEST_TMPDIR/sudo.log"
    printf '%s\n' "$output" | grep -qx "STARTED="
    # The closing summary names what is still owed.
    refute_sh 'printf "%s\\n" "$output" | grep -qx "WARNED="'
}

@test "cc1 overlay uninstall: a grumpyscreen that starts is published as started" {
    _wrap grumpyscreen "original grumpyscreen"

    run cosmos_restore
    [ "$status" -eq 0 ]

    contains "INFO: Starting grumpyscreen" "$output"
    printf '%s\n' "$output" | grep -qx "STARTED=1"
}

@test "cc1 overlay uninstall: a lower dir that is not a mount point is not trusted" {
    _no_root_bind
    grep -v " $LOWER " "$MOUNTS" > "$MOUNTS.new" && mv "$MOUNTS.new" "$MOUNTS"
    _image_ships grumpyscreen "a leftover copy, not the image"
    _wrap grumpyscreen "old grumpyscreen from the first install"

    run cosmos_restore
    [ "$status" -eq 0 ]

    contains "WARN: Cannot read the /etc overlay layers" "$output"
    grep -q "old grumpyscreen from the first install" "$UPPER/init.d/grumpyscreen"
}


# A root with no overlay on /etc: the backups are the originals.
_plain_etc() {
    printf '/dev/root / squashfs ro,relatime 0 0\n' > "$MOUNTS"
}

@test "cc1 uninstall: every wrapped sibling gets its backup back, a stale backup is only dropped" {
    _plain_etc
    _wrap grumpyscreen "stock grumpyscreen"
    _wrap atomscreen "stock atomscreen"
    # An upgrade already put the stock script back over our wrapper.
    printf '#!/bin/sh\n# restored by upgrade\n' > "$UPPER/init.d/guppyscreen"
    printf '#!/bin/sh\n# older copy\n' > "$UPPER/init.d/guppyscreen.helix-bak"

    run cosmos_restore
    [ "$status" -eq 0 ]

    local s want
    for s in grumpyscreen:"stock grumpyscreen" atomscreen:"stock atomscreen" guppyscreen:"restored by upgrade"; do
        want="${s#*:}" s="${s%%:*}"
        grep -q "$want" "$UPPER/init.d/$s" || fail "$s: not $want"
        refute grep -q HELIXSCREEN_WRAPPER "$UPPER/init.d/$s"
        [ ! -e "$UPPER/init.d/$s.helix-bak" ] || fail "$s: backup left"
    done
}

@test "cc1 uninstall: a wrapper with no backup stays, on a plain /etc" {
    _plain_etc
    _wrap grumpyscreen
    run cosmos_restore
    [ "$status" -eq 0 ]
    [ -f "$UPPER/init.d/grumpyscreen" ]
}

# Only the legacy invalid value is ours to revert.
@test "cc1 uninstall: cosmos.conf screen_ui is reverted only from 'helixscreen'" {
    local conf="$UPPER/klipper/config/cosmos.conf" had want
    while read -r had want; do
        printf '[ui]\nscreen_ui = %s\n' "$had" > "$conf"
        cosmos_restore >/dev/null
        grep -qx "screen_ui = $want" "$conf" || fail "screen_ui $had: $(cat "$conf")"
    done <<'EOF'
helixscreen grumpyscreen
guppyscreen guppyscreen
EOF
}
