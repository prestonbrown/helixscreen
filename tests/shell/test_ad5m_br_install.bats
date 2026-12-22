#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Verify `make install DESTDIR=...` produces the expected /opt/helixscreen/ layout.
# Uses a stub binary so we don't need a full cross-compile, in scratch_tree so
# the stubs and the parse land in a build/ of the test's own.

load helpers

STAGE_DIR=""

setup() {
    cd "$(scratch_tree)" || return 1
    STAGE_DIR="$(mktemp -d)"
    # Create stub binaries so install target doesn't fail on missing files
    mkdir -p build/ad5m-br/bin
    echo '#!/bin/sh' > build/ad5m-br/bin/helix-screen && chmod +x build/ad5m-br/bin/helix-screen
    echo '#!/bin/sh' > build/ad5m-br/bin/helix-splash && chmod +x build/ad5m-br/bin/helix-splash
}

teardown() {
    rm -rf "$STAGE_DIR"
    rm -f build/ad5m-br/bin/helix-screen build/ad5m-br/bin/helix-splash \
        build/ad5m-br/bin/libhelix-bluetooth.so
}

@test "install: lays down the whole /opt/helixscreen tree, without writable state or source scaffolding" {
    echo stub > build/ad5m-br/bin/libhelix-bluetooth.so
    run make install PLATFORM_TARGET=ad5m-br DESTDIR="$STAGE_DIR"
    [ "$status" -eq 0 ] || fail "install failed: $output"

    local root="$STAGE_DIR/opt/helixscreen" f
    [ -x "$root/bin/helix-screen" ]
    # The Bluetooth plugin sits beside the binary that dlopen()s it.
    for f in bin/libhelix-bluetooth.so ui_xml/globals.xml assets/config/printer_database.json \
             assets/config/platform/hooks-ad5m-kmod.sh; do
        [ -f "$root/$f" ] || fail "missing $f"
    done
    # Runtime state belongs under /data, not /opt.
    [ ! -d "$root/config" ] && [ ! -d "$root/cache" ] || fail "writable state in the install tree"
    f=$(find "$root/ui_xml" \( -name 'CMakeLists.txt' -o -name '*.cmake' -o -name '*.c' -o -name '*.h' \) -type f)
    [ -z "$f" ] || fail "source scaffolding shipped: $f"
}

@test "install: DESTDIR is mandatory — no install into system paths" {
    # Without DESTDIR, must not touch /opt
    run make install PLATFORM_TARGET=ad5m-br
    [ "$status" -ne 0 ]
    echo "$output" | grep -qE 'DESTDIR.*required|missing DESTDIR|DESTDIR is required' || {
        echo "Expected error about missing DESTDIR; got:"
        echo "$output"
        return 1
    }
}

@test "install: succeeds without a Bluetooth plugin on platforms that do not build one" {
    rm -f build/ad5m-br/bin/libhelix-bluetooth.so
    run make install PLATFORM_TARGET=ad5m-br DESTDIR="$STAGE_DIR"
    [ "$status" -eq 0 ]
    [ ! -e "$STAGE_DIR/opt/helixscreen/bin/libhelix-bluetooth.so" ]
}
