#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The helixscreen.service ExecStartPre that unbinds the framebuffer console:
# it runs on a board without a DRM card and leaves fbcon bound on one with a
# card, where the DRM backend's KD_GRAPHICS keeps kernel text off the UI and
# Ctrl+Alt+Fn needs fbcon to draw the console (#955), unless the settings force
# the fbdev backend. The setting is read by the shipped launcher's --print-env.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
UNIT="$WORKTREE_ROOT/config/helixscreen.service"

setup() {
    load helpers
    DRI="$BATS_TEST_TMPDIR/dri"
    VTCON="$BATS_TEST_TMPDIR/vtconsole"
    mkdir -p "$DRI" "$VTCON/vtcon1"
    echo 1 > "$VTCON/vtcon1/bind"
    # The launcher's trust gate refuses a group-writable env file.
    umask 022
    INSTALL="$BATS_TEST_TMPDIR/helixscreen"
    mkdir -p "$INSTALL/bin" "$INSTALL/config"
    cp "$WORKTREE_ROOT/scripts/helix-launcher.sh" "$INSTALL/bin/helix-launcher.sh"
    # The launcher refuses to answer from an install without its binary.
    printf '#!/bin/sh\nexit 0\n' > "$INSTALL/bin/helix-screen"
    chmod +x "$INSTALL/bin/helix-screen"
}

# The unit's own command, with systemd's $$ unescaped and the two system
# directories and the install dir pointed at this test's stand-ins. The
# ambient HELIX_DISPLAY_BACKEND is the test's own, as systemd's Environment=.
run_unbind_step() {
    local line cmd
    line=$(grep '^ExecStartPre=+/bin/sh -c .*vtconsole' "$UNIT")
    [ -n "$line" ]
    cmd=${line#"ExecStartPre=+/bin/sh -c '"}
    cmd=${cmd%"'"}
    cmd=$(printf '%s' "$cmd" | sed -e 's/\$\$/$/g' -e "s#/dev/dri#$DRI#g" \
        -e "s#/sys/class/vtconsole#$VTCON#g" -e "s#@@INSTALL_DIR@@#$INSTALL#g")
    /bin/sh -c "$cmd"
}

@test "service: no DRM card, so fbcon is unbound" {
    unset HELIX_DISPLAY_BACKEND
    run_unbind_step
    [ "$(cat "$VTCON/vtcon1/bind")" = "0" ]
}

@test "service: a DRM card keeps fbcon bound" {
    unset HELIX_DISPLAY_BACKEND
    : > "$DRI/card0"
    run_unbind_step
    [ "$(cat "$VTCON/vtcon1/bind")" = "1" ]
}

@test "service: helixscreen.env forcing fbdev unbinds fbcon despite a DRM card" {
    unset HELIX_DISPLAY_BACKEND
    : > "$DRI/card0"
    echo HELIX_DISPLAY_BACKEND=fbdev > "$INSTALL/config/helixscreen.env"
    run_unbind_step
    [ "$(cat "$VTCON/vtcon1/bind")" = "0" ]
}

@test "service: helixscreen.env forcing drm keeps fbcon bound" {
    unset HELIX_DISPLAY_BACKEND
    : > "$DRI/card0"
    echo HELIX_DISPLAY_BACKEND=drm > "$INSTALL/config/helixscreen.env"
    run_unbind_step
    [ "$(cat "$VTCON/vtcon1/bind")" = "1" ]
}

@test "service: an Environment= forcing fbdev unbinds fbcon despite a DRM card" {
    : > "$DRI/card0"
    HELIX_DISPLAY_BACKEND=fbdev run_unbind_step
    [ "$(cat "$VTCON/vtcon1/bind")" = "0" ]
}
