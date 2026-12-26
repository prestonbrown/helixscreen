#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for print_platform_banner() in main.sh.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
MAIN_SH="$WORKTREE_ROOT/scripts/lib/installer/main.sh"

setup() {
    load helpers
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"

    # Override the stub log_info from helpers.bash so we can capture output.
    # bats runs each test in a subshell, so this redefine is test-scoped.
    log_info() { printf '[INFO] %s\n' "$*"; }
    export -f log_info

    # BOLD/NC are unset in tests so substring matches are easy.
    BOLD=""
    NC=""

    # main.sh defines functions only; its traps would replace bats' own and
    # swallow a failing test's result.
    unset _HELIX_MAIN_SOURCED
    sed '/^trap /d' "$MAIN_SH" > "$BATS_TEST_TMPDIR/main.sh"
    . "$BATS_TEST_TMPDIR/main.sh"
}

# "pi" names the install package, not the machine, so on other hardware the
# board's own name leads (ad5x covers three FlashForge boards, #1714). A board
# that is its own package gets one line and no hardware lookup.
@test "print_platform_banner: the first line names what the user owns" {
    local platform board first second
    export HELIX_DT_MODEL="$BATS_TEST_TMPDIR/model"
    while IFS='|' read -r platform board first second; do
        echo "$board" > "$HELIX_DT_MODEL"
        if [ -n "$board" ]; then
            describe_hardware() { echo "$board"; }
            ad5x_board_name() { echo "$board"; }
        else
            describe_hardware() { echo "SHOULD NOT BE CALLED"; return 1; }
        fi
        run print_platform_banner "$platform"
        [ "$status" -eq 0 ] && [ "${lines[0]}" = "[INFO] $first" ] &&
            [[ "${lines[1]:-}" == "${second:+[INFO] $second}"* ]] ||
            fail "$platform on $board: $output"
        [ -n "$second" ] || [ "${#lines[@]}" -eq 1 ] || fail "$platform: more than one line: $output"
    done <<'EOF'
pi|Raspberry Pi 4 Model B Rev 1.4|Detected platform: pi|Hardware: Raspberry Pi 4 Model B Rev 1.4
pi|QIDI-class SBC (likely Q2/Plus, user: mks)|Detected hardware: QIDI-class SBC (likely Q2/Plus, user: mks)|Install package: pi
pi|BIGTREETECH SBC (BTT CB1)|Detected hardware: BIGTREETECH SBC (BTT CB1)|Install package: pi
pi|MKS-branded SBC (user: mks)|Detected hardware: MKS-branded SBC (user: mks)|Install package: pi
pi32|QIDI-class SBC (hostname: linaro-alip)|Detected hardware: QIDI-class SBC (hostname: linaro-alip)|Install package: pi32
pi32|Raspberry Pi Zero 2 W Rev 1.0|Detected platform: pi32|Hardware: Raspberry Pi Zero 2 W Rev 1.0
ad5x|FlashForge Creator 5 Pro|Detected hardware: FlashForge Creator 5 Pro|Install package: ad5x
ad5x|FlashForge AD5X|Detected hardware: FlashForge AD5X|Install package: ad5x
cc1|Elegoo Centauri Carbon|Detected platform: cc1|
cc1|Elegoo Centauri Carbon 2|Detected platform: cc2|
ad5m||Detected platform: ad5m|
k1||Detected platform: k1|
k2||Detected platform: k2|
snapmaker-u1||Detected platform: snapmaker-u1|
x86||Detected platform: x86|
EOF
}
