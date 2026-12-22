#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for resolve_platform_hook_key() (platform.sh) and the device-profile
# probe (scripts/device-profile.sh).
#
# These two are what keep the firmware-detection rules to a single
# implementation: the installer resolves the hook key, and mk/cross.mk's deploy
# targets ask for the same answer over ssh instead of deriving their own. A
# second copy drifts silently, so the cases below pin every flavor the resolver
# must answer for, not just the common one.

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
    TMP_DIR=""
    HOST_PLATFORM_HOOK_KEY=""

    unset _HELIX_PLATFORM_SOURCED _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    load helpers
}

# Rows are platform, AD5M firmware flavor, probed mod-host key, whether the host
# is a QIDI-class SBC, and the hook key. The platform outranks the flavor (an AD5X
# reports forge_x too, and the AD5M hook assumes a /data it lacks), and a probed
# mod host outranks both.
@test "resolve_platform_hook_key: each host gets its own hook, and the file exists" {
    local row plat flavor probe qidi want got
    for row in \
        "ad5m|forge_x||no|ad5m-forgex" \
        "ad5m|klipper_mod||no|ad5m-kmod" \
        "ad5m|zmod||no|ad5m-zmod" \
        "ad5m|stock||no|" \
        "ad5x|forge_x||no|ad5x" \
        "ad5x|forge_x|ad5x-forgex|no|ad5x-forgex" \
        "pi|||no|pi" \
        "pi32|||no|pi" \
        "pi|||yes|qidi" \
        "pi32|||yes|qidi" \
        "definitely-not-a-platform|||no|"; do
        IFS='|' read -r plat flavor probe qidi want <<<"$row"
        AD5M_FIRMWARE="$flavor"
        HOST_PLATFORM_HOOK_KEY="$probe"
        if [ "$qidi" = yes ]; then
            _is_qidi_class_sbc() { return 0; }
        else
            _is_qidi_class_sbc() { return 1; }
        fi
        got=$(resolve_platform_hook_key "$plat") || { echo "row: $row failed"; return 1; }
        [ "$got" = "$want" ] || { echo "row: $row gave $got"; return 1; }
        [ -z "$got" ] || [ -f "$WORKTREE_ROOT/assets/config/platform/hooks-$got.sh" ] ||
            { echo "row: $row: no hooks-$got.sh"; return 1; }
    done
}

# install_platform_hooks still consumes the resolver

@test "install_platform_hooks delegates to resolve_platform_hook_key" {
    # install_platform_hooks must not re-derive the key. Stub the resolver and
    # assert the deploy call follows ITS answer, not a recomputed one.
    unset _HELIX_MAIN_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/main.sh"

    resolve_platform_hook_key() { echo "sentinel-hook"; }
    deploy_platform_hooks() { echo "DEPLOYED:$2"; }
    platform="ad5m"
    AD5M_FIRMWARE="forge_x"

    run install_platform_hooks
    [ "$status" -eq 0 ]
    [ "$output" = "DEPLOYED:sentinel-hook" ]
}

# scripts/device-profile.sh

# set_install_paths logs: a line that is not KEY=VALUE reaches the makefile's
# $(filter) as noise, and a module loaded over a stub can exit with no output.
@test "device-profile probe runs under sh and prints every key and nothing else" {
    "$WORKTREE_ROOT/scripts/device-profile.sh" --emit > "$BATS_TEST_TMPDIR/probe.sh"
    run sh "$BATS_TEST_TMPDIR/probe.sh"
    [ "$status" -eq 0 ]
    local key
    for key in PLATFORM MOD_FLAVOR INSTALL_DIR INIT_SCRIPT_DEST PLATFORM_HOOK_KEY SERVICE_MECHANISM; do
        grep -q "^${key}=" <<<"$output" || { echo "missing key $key in: $output"; return 1; }
    done
    ! grep -qvE '^([A-Z_]+=.*)?$' <<<"$output" || { echo "non KEY=VALUE line: $output"; return 1; }
}
