#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The helixscreen.service ExecStartPre that unbinds the framebuffer console:
# it runs on a board without a DRM card and leaves fbcon bound on one with a
# card, where the DRM backend's KD_GRAPHICS keeps kernel text off the UI and
# Ctrl+Alt+Fn needs fbcon to draw the console (#955).

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
UNIT="$WORKTREE_ROOT/config/helixscreen.service"

setup() {
    load helpers
    DRI="$BATS_TEST_TMPDIR/dri"
    VTCON="$BATS_TEST_TMPDIR/vtconsole"
    mkdir -p "$DRI" "$VTCON/vtcon1"
    echo 1 > "$VTCON/vtcon1/bind"
}

# The unit's own command, with systemd's $$ unescaped and the two system
# directories pointed at this test's stand-ins.
run_unbind_step() {
    local line cmd
    line=$(grep '^ExecStartPre=+/bin/sh -c .*vtconsole' "$UNIT")
    [ -n "$line" ]
    cmd=${line#"ExecStartPre=+/bin/sh -c '"}
    cmd=${cmd%"'"}
    cmd=$(printf '%s' "$cmd" | sed -e 's/\$\$/$/g' -e "s#/dev/dri#$DRI#g" \
        -e "s#/sys/class/vtconsole#$VTCON#g")
    /bin/sh -c "$cmd"
}

@test "service: no DRM card, so fbcon is unbound" {
    run_unbind_step
    [ "$(cat "$VTCON/vtcon1/bind")" = "0" ]
}

@test "service: a DRM card keeps fbcon bound" {
    : > "$DRI/card0"
    run_unbind_step
    [ "$(cat "$VTCON/vtcon1/bind")" = "1" ]
}
