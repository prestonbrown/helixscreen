#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

load helpers

@test "pi32 targets link libstdc++ and libgcc statically" {
    for target in pi32 pi32-fbdev pi32-both; do
        run scratch_make -s PLATFORM_TARGET=$target CROSS_COMPILE= CC=gcc CXX=g++ print-target-ldflags
        [ "$status" -eq 0 ]
        echo "$output" | grep -qE '(^|\s)-static-libstdc\+\+(\s|$)' || {
            echo "$target TARGET_LDFLAGS lacks -static-libstdc++: $output"
            return 1
        }
        echo "$output" | grep -qE '(^|\s)-static-libgcc(\s|$)' || {
            echo "$target TARGET_LDFLAGS lacks -static-libgcc: $output"
            return 1
        }
    done
}
