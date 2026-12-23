#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Runs forgex.sh's display-mode and screen.sh patch functions against a mock
# mod tree. The screen.sh fixtures keep the upstream shapes (1.4.0/1.4.1 are
# identical; 1.4.2 differs), including the if/fi bodies a runaway unpatch eats.
# Paths come from HOST_MOD_ROOT, the seam host_profile.sh sets.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    MOCK_ROOT="$BATS_TEST_TMPDIR/root"

    # AD5X host-side layout by default, so every test in this file proves the
    # derivation. use_mod_root below switches the whole fixture onto another
    # layout (the AD5M/in-chroot /opt shape).
    MOD_ROOT="$MOCK_ROOT/usr/data/config/mod"
    use_mod_root "$MOD_ROOT"

    SUDO=""
    export SUDO

    source_forgex
    HOST_MOD_ROOT="$MOD_ROOT"
}

# Source configure_platform's module (main.sh) with its source-time traps
# stripped: an ERR trap left armed inside bats fires on the first failing
# assertion into an undefined error_handler and swallows bats' result line
# (same approach as test_mod_owned_competing_uis.bats).
source_main_platform() {
    local main_patched="$BATS_TEST_TMPDIR/main.sh"
    sed -e "/^trap /d" \
        "$WORKTREE_ROOT/scripts/lib/installer/main.sh" > "$main_patched"
    unset _HELIX_MAIN_SOURCED
    # shellcheck disable=SC1090
    . "$main_patched"
}

# Lay out a mod tree at $1 and point the path variables at it.
use_mod_root() {
    MOD_ROOT="$1"
    MOD_DATA="$(dirname "$MOD_ROOT")/mod_data"
    SCREEN_SH="$MOD_ROOT/.shell/screen.sh"
    VAR_CFG="$MOD_DATA/variables.cfg"
    PREV_DISPLAY_F="$MOD_DATA/helixscreen_prev_display"
    FORGEX_PRINTER_CFG="$(dirname "$MOD_ROOT")/printer.cfg"

    mkdir -p "$MOD_ROOT/.shell" \
             "$MOD_ROOT/.root" \
             "$MOD_ROOT/.bin/exec" \
             "$MOD_DATA"
    # The probe's marker (host_profile.sh looks for .shell/platform.sh).
    touch "$MOD_ROOT/.shell/platform.sh"
}

# Source the module UNMODIFIED plus the probe it derives its paths from.
source_forgex() {
    unset _HELIX_HOST_PROFILE_SOURCED _HELIX_FORGEX_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/forgex.sh"
}

write_variables_cfg() {
    cat > "$VAR_CFG" <<EOF
[Variables]
backlight = 100
display = '$1'
sound = 1
EOF
}

# printer.cfg beside the mod tree, with the display include the mod's own
# tooling keeps there (S00init at boot, zdisplay.sh on a SET_MOD). $1 is the
# include basename without .cfg: stock, feather, guppy or headless. The decoy
# includes mirror a real printer.cfg, which carries plenty of others.
write_printer_cfg() {
    cat > "$FORGEX_PRINTER_CFG" <<EOF
# Forge-X printer.cfg
[include ./mod/config/macros.cfg]
[include ./mod/config/$1.cfg]
[include ./mod/config/leds.cfg]
EOF
}

# A new run: no record, and uninstall_forgex's once-per-run latch open.
forget_takeover() {
    rm -f "$PREV_DISPLAY_F"
    unset _FORGEX_UNINSTALL_DONE _FORGEX_RESTORED_UI
}

current_display_mode() {
    sed -n "s/^display[[:space:]]*=[[:space:]]*'\([A-Z]*\)'.*/\1/p" "$VAR_CFG"
}

# The .root init scripts/launcher configure_forgex_display de-execs.
write_guppy_executables() {
    printf '#!/bin/sh\nexec guppyscreen\n' > "$MOD_ROOT/.root/S80guppyscreen"
    printf '#!/bin/sh\nexec guppyscreen.bin\n' > "$MOD_ROOT/.root/guppyscreen"
    printf '#!/bin/sh\nexec tslib\n' > "$MOD_ROOT/.root/S35tslib"
    chmod +x "$MOD_ROOT/.root/S80guppyscreen" \
             "$MOD_ROOT/.root/guppyscreen" \
             "$MOD_ROOT/.root/S35tslib"
}

# Forge-X 1.4.0 / 1.4.1 screen.sh: draw_loading, draw_splash, boot_message.
# Bodies follow the real file: the draw cases carry if/fi pairs and print_file
# / backlight carry if + exit 1 + fi -- bare `fi` lines the runaway-unpatch
# corruption case eats.
write_screen_sh_140() {
    cat > "$SCREEN_SH" <<'EOF'
#!/bin/bash
source /opt/config/mod/.shell/common.sh

load_version() {
    export MOD_VERSION=$(cat /opt/config/mod/version.txt)
}

print_message() {
    local text="$1"
    "$BINS/typer" -db batch --batch text -t "$text"
}

case "$1" in
    draw_loading)
        load_version

        if [ "$2" != "--no-clear" ]; then
            xzcat "$LOAD_IMG_XZ" > /dev/fb0
        fi

        "$BINS/typer" -db batch --batch text -t "v$MOD_VERSION"
    ;;

    draw_splash)
        load_version
        if [ "$2" != "--no-clear" ]; then
            xzcat "$SPLASH_IMG_XZ" > /dev/fb0
        fi
    ;;

    draw_status_bar)
        icon_wifi=$(printf '\uE146')
    ;;

    boot_message)
        shift
        if [ -z "$1" ]; then
            echo "message text is missing"
            exit 1
        fi

        args=("$@")
        for str in "${args[@]}"; do
            level="${str%%;;*}"
            echo "$level"
        done
    ;;

    print_file)
        if [ -z "$2" ]; then
            echo "File name is missing"
            exit 1
        fi

        print_message "$2"
    ;;

    backlight)
        value=$2
        if [ -z "$2" ]; then
            echo "Backlight value is missing"
            exit 1
        fi

        chroot "$MOD" /root/printer_data/py/backlight.py $value
    ;;
    *)
        echo "Usage: $0 <command> [args...]"
        exit 1
esac
EOF
    chmod +x "$SCREEN_SH"
}

# Forge-X 1.4.2: draw_loading and boot_message are gone; a long-running splash
# process driven over a control FIFO replaces them. Real-file shapes: the
# splash_* functions above the case, and print_file/backlight bodies carrying
# if + exit 1 + fi.
write_screen_sh_142() {
    cat > "$SCREEN_SH" <<'EOF'
#!/bin/bash
source /opt/config/mod/.shell/common.sh

splash_running() {
    [ -p "$SPLASH_CONTROL_FIFO" ] || return 1
    pidof splash > /dev/null 2>&1
}

splash_command() {
    local command="$1"
    shift

    case "$command" in
        subtitle)
            { printf 'subtitle %s\n' "$*" >&3; } 3<> "$SPLASH_CONTROL_FIFO"
        ;;
        stop)
            { printf 'stop\n' >&3; } 3<> "$SPLASH_CONTROL_FIFO"
        ;;
    esac
}

splash_start() {
    if splash_running; then
        return 0
    fi

    rm -f "$SPLASH_CONTROL_FIFO"

    "$BINS/splash" --control-fifo "$SPLASH_CONTROL_FIFO" \
        </dev/null >/dev/null 2>&1 &

    local attempts=0
    while [ ! -p "$SPLASH_CONTROL_FIFO" ] && [ "$attempts" -lt 50 ]; do
        sleep 0.1
        attempts=$((attempts + 1))
    done
}

splash_stop() {
    splash_command stop || return 0
}

draw_splash() {
    "$BINS/splash" --subtitle "$(splash_subtitle)" --static
}

case "$1" in
    splash_start)
        splash_start
    ;;

    splash_version)
        splash_set_version "$2"
    ;;

    splash_subtitle)
        splash_set_subtitle "$2"
    ;;

    splash_stop)
        splash_stop
    ;;

    draw_splash)
        draw_splash
    ;;

    draw_status_bar)
        icon_wifi=$(printf '\uE146')
    ;;

    print_file)
        if [ -z "$2" ]; then
            echo "File name is missing"
            exit 1
        fi

        print_message "$2"
    ;;

    backlight)
        value=$2
        if [ -z "$2" ]; then
            echo "Backlight value is missing"
            exit 1
        fi

        chroot "$MOD" /root/printer_data/py/backlight.py $value
    ;;
    *)
        echo "Usage: $0 splash_start|splash_version|splash_subtitle|splash_stop|draw_splash|<screen command> [args...]"
        exit 1
esac
EOF
    chmod +x "$SCREEN_SH"
}

# The backlight block a pre-smart-patch HelixScreen inserted (the spelling
# unpatch_forgex_screen_sh's old-style arm was written against).
apply_old_style_backlight_patch() {
    local tmp="$SCREEN_SH.oldstyle"
    awk '
    /^[[:space:]]*backlight\)/ {
        print
        print "        # Skip if HelixScreen is controlling the display"
        print "        if [ -f /tmp/helixscreen_active ]; then"
        print "            exit 0"
        print "        fi"
        next
    }
    { print }
    ' "$SCREEN_SH" > "$tmp"
    mv "$tmp" "$SCREEN_SH"
    chmod +x "$SCREEN_SH"
}

# A guard marker comment whose if/exit/fi was already eaten -- the mid-sequence
# state the review's uninstall corruption started from. Only the marker line
# is inserted.
apply_orphaned_guard_comment() {
    local label=$1
    local tmp="$SCREEN_SH.orphan"
    awk -v lbl="$label" '
    $0 ~ "^[[:space:]]*" lbl "\\)" {
        print
        print "        # Skip when HelixScreen is controlling display"
        next
    }
    { print }
    ' "$SCREEN_SH" > "$tmp"
    mv "$tmp" "$SCREEN_SH"
    chmod +x "$SCREEN_SH"
}

# Assert that the guard was inserted directly under a given case label.
assert_case_guarded() {
    local label=$1
    local body
    body=$(awk -v lbl="$label" '
        $0 ~ "^[[:space:]]*" lbl "\\)" { found=1; next }
        found { print; if (++n >= 5) exit }
    ' "$SCREEN_SH")
    printf '%s\n' "$body" | grep -q 'helixscreen_active' \
        || fail "case '${label})' is not guarded by /tmp/helixscreen_active"
}

assert_case_not_guarded() {
    local label=$1
    local body
    body=$(awk -v lbl="$label" '
        $0 ~ "^[[:space:]]*" lbl "\\)" { found=1; next }
        found { print; if (++n >= 5) exit }
    ' "$SCREEN_SH")
    if printf '%s\n' "$body" | grep -q 'helixscreen_active'; then
        fail "case '${label})' must NOT be guarded"
        return 1
    fi
    return 0
}

# --- configure_forgex_display: every mode must land on HEADLESS ---

# The record is the mode the printer had before HelixScreen took over, so a
# re-run (which finds our HEADLESS) keeps it and uninstall restores it.
@test "every arrival mode: install records it and lands on HEADLESS, uninstall restores it" {
    local arrival
    for arrival in STOCK FEATHER GUPPY HEADLESS; do
        forget_takeover
        write_guppy_executables
        write_variables_cfg "$arrival"
        # The second configure meets an include that still names the arrival
        # mode, so it must answer from the record.
        write_printer_cfg "${arrival,,}"
        configure_forgex_display || [ "$arrival" = HEADLESS ] || fail "$arrival: takeover failed"
        configure_forgex_display || true
        [ "$(current_display_mode)" = HEADLESS ] && [ "$(grep -c '^display' "$VAR_CFG")" -eq 1 ] ||
            fail "$arrival: display is $(current_display_mode)"
        [ "$(cat "$PREV_DISPLAY_F")" = "$arrival" ] || fail "$arrival: recorded $(cat "$PREV_DISPLAY_F")"
        [ "$arrival" != FEATHER ] || [ ! -x "$MOD_ROOT/.root/guppyscreen" ] ||
            fail "$arrival: the GuppyScreen launcher is still executable"
        uninstall_forgex
        [ "$(current_display_mode)" = "$arrival" ] || fail "$arrival: restored $(current_display_mode)"
    done
}

@test "an unmatched display spelling fails the takeover instead of returning success" {
    # Regression: with the init scripts present the chmod arms set changed=true
    # and the function returned 0 even though the display line itself was
    # never rewritten -- a future Forge-X mode string silently kept the vendor
    # UI drawing over HelixScreen while the install reported success.
    write_variables_cfg TFT
    write_guppy_executables

    run configure_forgex_display
    [ "$status" -ne 0 ] || fail "reported success without rewriting the display mode"
    [ "$(current_display_mode)" = "TFT" ]
}

# Without the record, uninstall cannot know the pre-install mode.
@test "a record write that fails fails the takeover and leaves variables.cfg byte-identical" {
    local shim="$BATS_TEST_TMPDIR/sudo-fail-record"
    printf '#!/bin/sh\n[ "$1" = tee ] && [ "$2" = "%s" ] && exit 1\nexec "$@"\n' "$PREV_DISPLAY_F" > "$shim"
    chmod +x "$shim"
    SUDO="$shim"
    export SUDO
    write_printer_cfg stock

    local shape
    for shape in "[Variables]\nbacklight = 100\ndisplay = 'STOCK'\n" "[Variables]"; do
        printf '%b' "$shape" > "$VAR_CFG"
        cp "$VAR_CFG" "$BATS_TEST_TMPDIR/before.cfg"
        run configure_forgex_display
        [ "$status" -ne 0 ] || fail "$shape: takeover reported success without a record"
        cmp -s "$VAR_CFG" "$BATS_TEST_TMPDIR/before.cfg" || fail "$shape: variables.cfg changed"
        [ ! -e "$PREV_DISPLAY_F" ]
    done
}

# --- the record is what the machine RUNS ---
# variables.cfg holds the next boot's mode, printer.cfg's include the running one.

@test "an arrival whose printer.cfg runs a different mode than variables.cfg refuses the takeover" {
    # The install must stop and say so: rebooting lets the mod's boot tooling
    # reconcile the include to the variable, and the re-run then records a
    # mode that is actually running.
    write_variables_cfg GUPPY
    write_printer_cfg stock
    log_error() { echo "[ERROR] $1"; }

    run configure_forgex_display

    [ "$status" -ne 0 ] || fail "takeover accepted a variables.cfg/printer.cfg pair that disagrees"
    [ "$(current_display_mode)" = "GUPPY" ] \
        || fail "the refused takeover still rewrote the display mode"
    [ ! -e "$PREV_DISPLAY_F" ] \
        || fail "the refused takeover still wrote a record"
    contains "GUPPY" "$output"
    contains "STOCK" "$output"
    contains "Reboot" "$output"
}

@test "a commented include is ignored, and no include records the variables.cfg mode with a warning" {
    write_variables_cfg GUPPY
    printf '#[include ./mod/config/stock.cfg]\n[include ./mod/config/guppy.cfg]\n' > "$FORGEX_PRINTER_CFG"
    [ "$(forgex_running_display_mode)" = "GUPPY" ] || fail "a commented include answered"
    run configure_forgex_display
    [ "$status" -eq 0 ] || fail "refused an agreeing pair: $output"

    forget_takeover
    write_variables_cfg FEATHER
    printf '[include ./mod/config/printer_vars.cfg]\n' > "$FORGEX_PRINTER_CFG"
    log_warn() { echo "[WARN] $1"; }
    run configure_forgex_display
    [ "$status" -eq 0 ] || fail "takeover failed with no display include: $output"
    [ "$(cat "$PREV_DISPLAY_F")" = "FEATHER" ]
    contains "could not be confirmed" "$output"
}

# --- a fresh Forge-X has no display key ---
#
# A fresh variables.cfg is a bare header with no newline; printer.cfg's include
# is the only evidence of the mode, and HEADLESS is never a default.

write_fresh_variables_cfg() {
    printf '[Variables]' > "$VAR_CFG"
}

@test "a fresh variables.cfg with no display key takes the mode printer.cfg runs, and gives it back" {
    log_warn() { echo "[WARN] $1"; }
    local include want
    while read -r include want; do
        forget_takeover
        write_fresh_variables_cfg
        write_printer_cfg "$include"
        run configure_forgex_display
        [ "$status" -eq 0 ] || fail "$include: takeover refused: $output"
        lacks "[WARN]" "$output"
        [ "$(cat "$PREV_DISPLAY_F")" = "$want" ] || fail "$include: recorded $(cat "$PREV_DISPLAY_F")"
        [ "$(cat "$VAR_CFG")" = "$(printf "[Variables]\ndisplay = 'HEADLESS'")" ] ||
            fail "$include: $(cat "$VAR_CFG")"
        uninstall_forgex
        grep -qx "display = '$want'" "$VAR_CFG" || fail "$include: restored $(current_display_mode)"
    done <<'EOF'
stock STOCK
feather FEATHER
EOF
}

@test "no display key with no include, or a HEADLESS one, refuses and leaves variables.cfg alone" {
    local include
    for include in printer_vars headless; do
        write_fresh_variables_cfg
        write_printer_cfg "$include"
        cp "$VAR_CFG" "$BATS_TEST_TMPDIR/before.cfg"
        run configure_forgex_display
        [ "$status" -ne 0 ] || fail "$include: took over with no usable evidence"
        cmp -s "$VAR_CFG" "$BATS_TEST_TMPDIR/before.cfg" || fail "$include: variables.cfg changed"
        [ ! -e "$PREV_DISPLAY_F" ] || fail "$include: wrote a record"
    done
}

# Take over a variables.cfg holding $1 (printf %b), on a STOCK-running printer.
fresh_takeover_of() {
    printf '%b' "$1" > "$VAR_CFG"
    write_printer_cfg stock
    run configure_forgex_display
    [ "$status" -eq 0 ] || fail "takeover refused: $output"
}

@test "every hand-edited variables.cfg shape ends with one header first and one HEADLESS line" {
    local shape want
    while IFS='|' read -r shape want; do
        rm -f "$PREV_DISPLAY_F"
        fresh_takeover_of "$shape"
        [ "$(cat "$VAR_CFG")" = "$(printf '%b' "$want")" ] || fail "[$shape]: got $(cat -A "$VAR_CFG")"
    done <<'EOF'
|[Variables]\ndisplay = 'HEADLESS'
sound = 1\n|[Variables]\ndisplay = 'HEADLESS'\nsound = 1
[Variables]\n|[Variables]\ndisplay = 'HEADLESS'
[Variables]\r\nsound = 1\r\n|[Variables]\r\ndisplay = 'HEADLESS'\nsound = 1\r
[Variables]\n#display = 'STOCK'\n|[Variables]\ndisplay = 'HEADLESS'\n#display = 'STOCK'
EOF
}

# --- configure_platform: a failed takeover fails the install ---

@test "configure_platform fails exactly when the display takeover fails" {
    # An install that continued past a failed takeover would report success
    # while two UIs fight over the framebuffer.
    source_main_platform
    AD5M_FIRMWARE=forge_x
    dismiss_forgex_feather_promo() { echo "ran dismiss_forgex_feather_promo"; }
    patch_forgex_screen_sh() { echo "ran patch_forgex_screen_sh"; }
    patch_forgex_screen_drawing() { echo "ran patch_forgex_screen_drawing"; }
    install_forgex_logged_wrapper() { echo "ran install_forgex_logged_wrapper"; }
    disable_stock_firmware_ui() { :; }
    log_error() { echo "[ERROR] $1"; }

    configure_forgex_display() { return 1; }
    run configure_platform
    [ "$status" -ne 0 ] || fail "configure_platform masked the failed takeover"
    contains "display takeover failed" "$output"

    configure_forgex_display() { return 0; }
    run configure_platform
    [ "$status" -eq 0 ] || fail "configure_platform failed after a successful takeover: $output"
    local step
    for step in dismiss_forgex_feather_promo patch_forgex_screen_sh patch_forgex_screen_drawing install_forgex_logged_wrapper; do
        contains "ran $step" "$output"
    done
}

# --- patch_forgex_screen_sh: the smart backlight guard ---

@test "backlight patch guards the backlight case once and keeps screen.sh valid" {
    local version
    for version in 140 142; do
        "write_screen_sh_$version"
        run patch_forgex_screen_sh
        [ "$status" -eq 0 ] || fail "$version: status $status"
        patch_forgex_screen_sh
        assert_case_guarded backlight
        [ "$(grep -c 'helixscreen_active' "$SCREEN_SH")" -eq 1 ] && bash -n "$SCREEN_SH" || fail "$version"
    done
}

# --- patch_forgex_screen_drawing: guard what is actually present ---

# 1.4.2's splash_start launches a process that owns /dev/fb0; splash_stop must
# stay unguarded or that process is stranded on screen.
@test "screen drawing patch guards exactly the draw commands each version has, once" {
    local version guarded label
    while read -r version guarded; do
        "write_screen_sh_$version"
        patch_forgex_screen_drawing
        patch_forgex_screen_drawing
        bash -n "$SCREEN_SH" || fail "$version: invalid shell"
        for label in $guarded; do assert_case_guarded "$label"; done
        assert_case_not_guarded backlight
        [ "$version" = 140 ] || assert_case_not_guarded splash_stop
        [ "$(grep -c 'helixscreen_active' "$SCREEN_SH")" -eq "$(echo $guarded | wc -w)" ] ||
            fail "$version: guard count"
    done <<'EOF'
140 draw_loading draw_splash boot_message
142 draw_splash splash_start
EOF
}

@test "screen drawing patch fails when no known draw command is present" {
    # A future Forge-X that renames every draw command must not be reported as
    # successfully patched. This is the silent-half-application guard: the old
    # implementation grepped the whole file for helixscreen_active, so one
    # surviving match vouched for every label it had failed to find.
    cat > "$SCREEN_SH" <<'EOF'
#!/bin/bash
case "$1" in
    render_boot_ui)
        do_render
    ;;
esac
EOF
    chmod +x "$SCREEN_SH"
    run patch_forgex_screen_drawing
    [ "$status" -ne 0 ] || fail "reported success without guarding anything"
}

# --- patch/unpatch sequences must never corrupt screen.sh ---

@test "install sequence over a legacy-patched screen.sh stays valid (1.4.0)" {
    # Drawing guards plus an old-style backlight block: removing the latter by
    # line pattern would leave the guards' exit/fi unbalanced.
    write_screen_sh_140
    patch_forgex_screen_drawing
    apply_old_style_backlight_patch
    bash -n "$SCREEN_SH"

    run patch_forgex_screen_sh
    [ "$status" -eq 0 ]
    bash -n "$SCREEN_SH"
    # The draw guards must survive the old-style removal...
    assert_case_guarded draw_loading
    assert_case_guarded boot_message
    # ...and the smart backlight patch must replace the old-style block.
    assert_case_guarded backlight
    refute_grep 'Skip if HelixScreen is controlling the display' "$SCREEN_SH"
}

@test "uninstall sequence restores a pristine screen.sh byte-for-byte" {
    local version
    for version in 140 142; do
        "write_screen_sh_$version"
        cp "$SCREEN_SH" "$BATS_TEST_TMPDIR/pristine.sh"
        patch_forgex_screen_sh
        patch_forgex_screen_drawing
        forget_takeover
        uninstall_forgex
        cmp "$BATS_TEST_TMPDIR/pristine.sh" "$SCREEN_SH" || fail "$version: not restored"
    done
}

@test "an orphaned guard comment cannot corrupt screen.sh" {
    # An unpatch eats at most its own marker, never on to the next bare fi.
    write_screen_sh_142
    apply_orphaned_guard_comment splash_start
    local lines_before
    lines_before=$(wc -l < "$SCREEN_SH")

    run unpatch_forgex_screen_drawing
    bash -n "$SCREEN_SH" || fail "screen.sh corrupted"

    # At most the marker itself may disappear - a runaway strip shows up as a
    # multi-line gap.
    local lines_after
    lines_after=$(wc -l < "$SCREEN_SH")
    [ "$lines_after" -ge $((lines_before - 1)) ] \
        || fail "unpatch removed $((lines_before - lines_after)) lines from a one-marker file"
}

@test "forgex_apply_patch rejects a broken candidate and leaves the original untouched" {
    write_screen_sh_142
    cp "$SCREEN_SH" "$BATS_TEST_TMPDIR/before.sh"
    printf '#!/bin/bash\nif [ -f /tmp/helixscreen_active ]; then\n' > "$SCREEN_SH.tmp"

    run forgex_apply_patch "$SCREEN_SH.tmp" "$SCREEN_SH"
    [ "$status" -ne 0 ] || fail "installed a candidate that does not parse"
    cmp "$BATS_TEST_TMPDIR/before.sh" "$SCREEN_SH" \
        || fail "original screen.sh was modified by a rejected candidate"
    [ ! -e "$SCREEN_SH.tmp" ]
}

@test "with no record, uninstall restores what printer.cfg runs, else GUPPY with a warning" {
    # HEADLESS with no HelixScreen is a printer with no UI, so a spoken
    # fallback beats a refusal.
    log_warn() { echo "[WARN] $1"; }
    write_variables_cfg HEADLESS
    write_printer_cfg feather
    uninstall_forgex
    [ "$(current_display_mode)" = "FEATHER" ] || fail "include ignored: $(current_display_mode)"
    [[ "${restored_ui:-}" == *Feather* ]] || fail "restored_ui: ${restored_ui:-<empty>}"

    forget_takeover
    write_variables_cfg HEADLESS
    rm "$FORGEX_PRINTER_CFG"
    uninstall_forgex >"$BATS_TEST_TMPDIR/uninstall.log" 2>&1
    [ "$(current_display_mode)" = "GUPPY" ] || fail "no fallback: $(current_display_mode)"
    local phrase
    for phrase in "could not be determined" fallback SET_MOD; do
        grep -q "$phrase" "$BATS_TEST_TMPDIR/uninstall.log" || fail "no warning: $phrase"
    done
}

@test "uninstall_forgex restores the display once per run (stacked callers)" {
    # A second call in one process finds the record consumed and must not fall
    # back to GUPPY.
    write_variables_cfg HEADLESS
    printf 'HEADLESS\n' > "$PREV_DISPLAY_F"

    uninstall_forgex
    uninstall_forgex
    uninstall_forgex

    [ "$(current_display_mode)" = "HEADLESS" ] \
        || fail "a stacked second call rewrote HEADLESS to $(current_display_mode)"
    [ ! -e "$PREV_DISPLAY_F" ]
}

@test "a display moved off HEADLESS keeps its pre-install record" {
    # ForgeX's tooling can move the display after install; the record is the
    # only copy of the pre-install mode.
    write_variables_cfg FEATHER
    configure_forgex_display
    [ "$(cat "$PREV_DISPLAY_F")" = "FEATHER" ]
    write_variables_cfg GUPPY

    log_warn() { echo "[WARN] $1"; }
    unset restored_ui
    uninstall_forgex >"$BATS_TEST_TMPDIR/uninstall.log" 2>&1

    [ "$(current_display_mode)" = "GUPPY" ] \
        || fail "uninstall rewrote a display mode it did not install"
    [ "$(cat "$PREV_DISPLAY_F")" = "FEATHER" ] \
        || fail "pre-install record destroyed without being used"
    [ -z "${restored_ui:-}" ] \
        || fail "uninstall claimed a restore that did not happen: $restored_ui"
    grep -q "no longer HEADLESS" "$BATS_TEST_TMPDIR/uninstall.log" \
        || fail "no log line explains the skipped restore"
}

@test "a restore that cannot rewrite variables.cfg keeps the record" {
    write_variables_cfg FEATHER
    configure_forgex_display
    local shim="$BATS_TEST_TMPDIR/sudo-fail-sed"
    cat > "$shim" <<EOF
#!/bin/sh
if [ "\$1" = "sed" ]; then
    exit 1
fi
exec "\$@"
EOF
    chmod +x "$shim"
    SUDO="$shim"
    export SUDO

    uninstall_forgex

    [ "$(current_display_mode)" = "HEADLESS" ] \
        || fail "variables.cfg was rewritten despite the failed restore"
    [ "$(cat "$PREV_DISPLAY_F")" = "FEATHER" ] \
        || fail "record consumed by a restore that did not happen"
}

# --- the restored-UI report must name what was actually restored ---

@test "restored-ui report names only the UI that is actually coming back" {
    write_guppy_executables
    local arrival install want
    while read -r arrival install want; do
        forget_takeover
        write_variables_cfg "$arrival"
        [ "$install" = no ] || configure_forgex_display || true
        unset restored_ui
        uninstall_forgex
        case "$want:${restored_ui:-}" in
            nothing:) ;;
            Feather:*GuppyScreen*) fail "$arrival: claims GuppyScreen: $restored_ui" ;;
            Feather:*Feather* | GuppyScreen:*GuppyScreen*) ;;
            *) fail "$arrival: want $want, restored_ui=${restored_ui:-<empty>}" ;;
        esac
    done <<'EOF'
FEATHER yes Feather
HEADLESS no GuppyScreen
HEADLESS yes nothing
EOF
}

# --- paths derive from the probe ---

@test "host_profile_probe drives the forgex paths, on the in-chroot /opt layout too" {
    local root
    for root in "$MOD_ROOT" "$MOCK_ROOT/opt/config/mod"; do
        use_mod_root "$root"
        unset HOST_MOD_ROOT
        export HELIX_MOD_TREE_CANDIDATES="$root"
        host_profile_probe
        [ "$HOST_MOD_ROOT" = "$root" ] || fail "probe: $HOST_MOD_ROOT"
        write_variables_cfg GUPPY
        configure_forgex_display
        [ "$(current_display_mode)" = "HEADLESS" ] && [ "$(cat "$PREV_DISPLAY_F")" = "GUPPY" ] ||
            fail "$root: takeover"
    done
}

@test "without a probe the paths fall back to the AD5M in-chroot layout" {
    unset HOST_MOD_ROOT
    [ "$(forgex_mod_root)" = "/opt/config/mod" ]
    [ "$(forgex_mod_data)" = "/opt/config/mod_data" ]
    [ "$(forgex_prev_display_f)" = "/opt/config/mod_data/helixscreen_prev_display" ]
    [ "$(forgex_printer_cfg)" = "/opt/config/printer.cfg" ]
}
