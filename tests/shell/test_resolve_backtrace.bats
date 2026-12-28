#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for scripts/resolve-backtrace.sh
# Verifies backtrace address resolution against symbol map files.

SCRIPT="scripts/resolve-backtrace.sh"

setup() {
    load helpers
    TEST_DIR="$(mktemp -d)"

    # Create a mock symbol file (nm -nC output format)
    cat > "$TEST_DIR/test.sym" << 'EOF'
0000000000400000 T _start
0000000000400100 T main
0000000000400200 T PrinterState::update()
0000000000400400 T WebSocketClient::connect(std::string const&)
0000000000400800 T lv_obj_create
0000000000401000 T __libc_start_main
EOF
}

teardown() {
    rm -rf "$TEST_DIR"
}

@test "a pi request never resolves against the native build/bin/helix-screen" {
    export HELIX_SYM_FILE="$TEST_DIR/test.sym"
    local script_path a2l_log
    script_path="$(pwd)/$SCRIPT"
    a2l_log="$TEST_DIR/a2l.log"
    mock_command_script "aarch64-linux-gnu-addr2line" "printf '%s\n' \"\$*\" >> '$a2l_log'; exit 1"

    mkdir -p "$TEST_DIR/cwd/build/bin"
    printf '#!/bin/sh\n' > "$TEST_DIR/cwd/build/bin/helix-screen"
    chmod +x "$TEST_DIR/cwd/build/bin/helix-screen"

    cd "$TEST_DIR/cwd"
    run bash "$script_path" 0.9.9 pi 0x400150
    [ "$status" -eq 0 ]
    refute_grep "build/bin/helix-screen" "$a2l_log"
}

@test "resolves to the nearest symbol, and does not shift a non-PIE map by its load base" {
    export HELIX_SYM_FILE="$TEST_DIR/test.sym"
    local base
    for base in "" "--base 0x400000"; do
        run bash "$SCRIPT" $base 0.9.9 k1 0x400150
        [ "$status" -eq 0 ] && [[ "$output" == *"main+0x50"* ]] || { echo "row '$base': $output"; return 1; }
    done
}

@test "still subtracts the load base from a PIE symbol map" {
    cat > "$TEST_DIR/pie.sym" << 'EOF'
0000000000001000 T _start
0000000000002000 T main
0000000000003000 T PrinterState::update()
EOF
    export HELIX_SYM_FILE="$TEST_DIR/pie.sym"
    run bash "$SCRIPT" --base 0xaaaa0000 0.9.9 pi 0xaaaa2050
    [ "$status" -eq 0 ]
    [[ "$output" == *"main+0x50"* ]]
}

# A crash file whose mapped executable is the given path, with no platform line.
write_mapped_crash() {
    cat > "$TEST_DIR/crash.txt" << EOF2
version:0.9.9
load_base:0x400000
bt:0x400150
map:00400000-00500000 r-xp 00000000 b3:02 1234 $1
EOF2
}

@test "a pi crash mapped from helix-screen-fbdev resolves against pi-fbdev" {
    export HELIX_SYM_FILE="$TEST_DIR/test.sym"
    write_mapped_crash /home/m1/helixscreen/bin/helix-screen-fbdev
    run bash "$SCRIPT" --crash-file "$TEST_DIR/crash.txt" pi
    [ "$status" -eq 0 ]
    contains "using platform pi-fbdev" "$output"
    contains "against v0.9.9/pi-fbdev" "$output"
}
