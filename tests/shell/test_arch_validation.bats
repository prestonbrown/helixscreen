#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for validate_binary_architecture() in scripts/lib/installer/release.sh

RELEASE_SH="scripts/lib/installer/release.sh"

setup() {
    source tests/shell/helpers.bash
    export GITHUB_REPO="prestonbrown/helixscreen"
    source "$RELEASE_SH"
}

# Write a fake binary of kind $2 (arm32, aarch64, mips, x86, text, short, empty,
# absent) at $1.
make_binary() {
    rm -f "$1"
    case "$2" in
        arm32 | aarch64 | mips) "create_fake_${2}_elf" "$1" ;;
        x86) printf '\x7fELF\x02\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\x3e\x00' > "$1" ;;
        text) echo "not an ELF file at all" > "$1" ;;
        short) printf '\x7fELF\x01' > "$1" ;;
        empty) : > "$1" ;;
        absent) ;;
    esac
}

@test "validate_binary_architecture: each platform takes only its own ELF kind" {
    local platform right kind want
    while read -r platform right; do
        for kind in arm32 aarch64 mips x86; do
            make_binary "$BATS_TEST_TMPDIR/bin.$kind" "$kind"
            run validate_binary_architecture "$BATS_TEST_TMPDIR/bin.$kind" "$platform"
            [ "$kind" = "$right" ] && want=0 || want=1
            [ "$status" -eq "$want" ] || fail "$platform with $kind: status $status"
        done
    done <<'EOF'
ad5m arm32
cc1 arm32
pi32 arm32
pi aarch64
k1 mips
ad5x mips
k2 arm32
snapmaker-u1 aarch64
x86 x86
EOF
}

@test "validate_binary_architecture: unreadable binaries are refused" {
    local kind
    for kind in absent text short empty; do
        make_binary "$BATS_TEST_TMPDIR/candidate" "$kind"
        run validate_binary_architecture "$BATS_TEST_TMPDIR/candidate" ad5m
        [ "$status" -eq 1 ] || fail "$kind binary: status $status"
    done
}

@test "validate_binary_architecture: unknown platform skips validation" {
    local binary="$BATS_TEST_TMPDIR/helix-screen"
    create_fake_arm32_elf "$binary"
    run validate_binary_architecture "$binary" "windows"
    [ "$status" -eq 0 ]
}

# --- Hex-reader fallback chain (see validate_binary_architecture) ---
#
# Tools are shadowed on PATH as on real devices; a valid binary still validates.

# Shadow the named commands with a stub behaving like $2 ("missing" or "segv").
_shadow_tools() {
    local mode=$1; shift
    mkdir -p "$BATS_TEST_TMPDIR/bin"
    local t
    for t in "$@"; do
        if [ "$mode" = "segv" ]; then
            printf '#!/bin/sh\nkill -SEGV $$\n' > "$BATS_TEST_TMPDIR/bin/$t"
        else
            printf '#!/bin/sh\necho "%s: not found" >&2\nexit 127\n' "$t" > "$BATS_TEST_TMPDIR/bin/$t"
        fi
        chmod +x "$BATS_TEST_TMPDIR/bin/$t"
    done
    export PATH="$BATS_TEST_TMPDIR/bin:$PATH"
}

@test "validate_binary_architecture: a broken or missing hex reader falls back to another" {
    local binary="$BATS_TEST_TMPDIR/helix-screen" mode tools path="$PATH"
    create_fake_arm32_elf "$binary"
    # A segfaulting dd (Pi CM4 libarmmem), no hexdump (BTT CB1), only hexdump
    # (Elegoo CC1).
    while read -r mode tools; do
        rm -rf "$BATS_TEST_TMPDIR/bin"
        PATH="$path"
        _shadow_tools "$mode" $tools
        run validate_binary_architecture "$binary" pi32
        [ "$status" -eq 0 ] || fail "$mode $tools: status $status: $output"
    done <<'EOF'
segv dd
missing hexdump
missing od xxd
EOF
}

@test "validate_binary_architecture: an od emitting address offsets falls through, not misread" {
    local binary="$BATS_TEST_TMPDIR/helix-screen"
    create_fake_arm32_elf "$binary"
    # hexdump absent, and od ignores -A n so it prefixes an offset column.
    _shadow_tools missing hexdump
    mkdir -p "$BATS_TEST_TMPDIR/bin"
    printf '#!/bin/sh\necho "0000000 7f 45 4c 46 01 01 01 00"\n' > "$BATS_TEST_TMPDIR/bin/od"
    chmod +x "$BATS_TEST_TMPDIR/bin/od"
    # xxd must still carry it to a correct verdict.
    run validate_binary_architecture "$binary" "pi32"
    [ "$status" -eq 0 ]
}

@test "validate_binary_architecture: no working hex reader at all reports read failure" {
    local binary="$BATS_TEST_TMPDIR/helix-screen"
    create_fake_arm32_elf "$binary"
    _shadow_tools missing hexdump od xxd dd
    # helpers.bash stubs log_error to a no-op; override it to capture the text.
    log_error() { echo "$@"; }
    export -f log_error
    run validate_binary_architecture "$binary" "pi32"
    [ "$status" -eq 1 ]
    [[ "$output" == *"no working hex reader"* ]]
}
