#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

# Verify PLATFORM_TARGET=ad5m-br is recognized by the Makefile and produces
# the expected CFLAGS/LDFLAGS (no -static, no strip, toolchain-neutral).

load helpers

setup() {
    cd "$(scratch_tree)" || return 1
}

# Buildroot's TARGET_CONFIGURE_OPTS passes the toolchain as CC/CXX and never sets
# CROSS_COMPILE. The build must still take the cross path: target tuning, and no
# host include path, which Buildroot's compiler wrapper refuses outright.
@test "ad5m-br: a Buildroot-style CC builds a dynamic, unstripped AD5M binary" {
    local cc=/opt/br/host/bin/arm-buildroot-linux-gnueabihf-gcc flags want
    run env -u CROSS_COMPILE make -n PLATFORM_TARGET=ad5m-br CC="$cc" CXX="${cc%gcc}g++" \
        print-cxxflags print-target-cflags print-target-ldflags print-strip
    [ "$status" -eq 0 ] || { echo "$output"; return 1; }
    flags="$output"
    for want in mtune=cortex-a7 mfpu=neon-vfpv4 DHELIX_PLATFORM_AD5M DHELIX_HAS_SOUND; do
        grep -q -- "$want" <<<"$flags" || { echo "missing: $want"; echo "$flags"; return 1; }
    done
    # AD5M is fixed at compile time: Klipper Mod's chroot need not show the armv7
    # probe's markers.
    for want in DHELIX_PLATFORM_ARMV7 DHELIX_HAS_TRACKER /usr/include/libusb-1.0 \
        STRIP_BINARY=yes '(^|[[:space:]])-static([[:space:]]|$)'; do
        ! grep -qE -- "$want" <<<"$flags" || { echo "unexpected: $want"; echo "$flags"; return 1; }
    done
}

@test "ad5m-br: a cross build links OpenSSL dynamically and no libusb" {
    run make -n PLATFORM_TARGET=ad5m-br CROSS_COMPILE=arm-buildroot-linux-gnueabihf- CC=gcc CXX=g++ print-ldflags
    [ "$status" -eq 0 ]
    grep -q -- '-lssl' <<<"$output" || { echo "$output"; return 1; }
    ! grep -qE -- '-Wl,-Bstatic[[:space:]]+-lssl|-lusb-1\.0' <<<"$output" || { echo "$output"; return 1; }
}

@test "ad5m and cc1 spell the one armv7 build" {
    local armv7 spelled
    # print-cxxflags heads its output with the spelling it was given; the flags are
    # what must match.
    run make -n PLATFORM_TARGET=armv7 CROSS_COMPILE= CC=gcc CXX=g++ print-cxxflags
    [ "$status" -eq 0 ]
    armv7=$(echo "$output" | grep -v '^Building for:')
    echo "$armv7" | grep -q 'DHELIX_PLATFORM_ARMV7' || {
        echo "Expected -DHELIX_PLATFORM_ARMV7 in armv7 CXXFLAGS:"
        echo "$armv7"
        return 1
    }
    for target in ad5m cc1; do
        run make -n PLATFORM_TARGET=$target CROSS_COMPILE= CC=gcc CXX=g++ print-cxxflags
        [ "$status" -eq 0 ]
        spelled=$(echo "$output" | grep -v '^Building for:')
        [ "$spelled" = "$armv7" ] || {
            echo "$target CXXFLAGS differ from armv7's:"
            diff <(echo "$armv7") <(echo "$spelled")
            return 1
        }
    done
}

# The tracker needs a render source. ad5m's PWM buzzer has none, so its note
# fallback is not print-safe; ad5x plays it through the jz PC speaker.
@test "ad5m and ad5x: each gets the sound backends its speaker can drive" {
    local row target want reject flag
    for row in "ad5m|DHELIX_HAS_SOUND DHELIX_HAS_PWM_SOUND|DHELIX_HAS_TRACKER" \
        "ad5x|DHELIX_HAS_TRACKER|"; do
        IFS='|' read -r target want reject <<<"$row"
        run make -n PLATFORM_TARGET=$target CROSS_COMPILE= CC=gcc CXX=g++ print-cxxflags
        [ "$status" -eq 0 ] || { echo "row: $row"; return 1; }
        for flag in $want; do
            grep -q "$flag" <<<"$output" || { echo "row: $target misses $flag"; return 1; }
        done
        for flag in $reject; do
            ! grep -q "$flag" <<<"$output" || { echo "row: $target has $flag"; return 1; }
        done
    done
}
