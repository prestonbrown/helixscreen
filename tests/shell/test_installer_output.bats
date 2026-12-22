#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The installer's output layer in common.sh: what reaches the screen, what
# reaches the log file, and how terminal, color and UTF-8 are decided.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers
    skip_line_tracking
    unset HELIX_INSTALL_VERBOSE COLORTERM NO_COLOR HELIX_INSTALL_LOGO LC_TERMINAL TERM_PROGRAM
    export HELIX_INSTALL_TTY=0
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
}

@test "what reaches the screen, and the log with its buffered early lines and no color" {
    run log_info "detail line"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
    HELIX_INSTALL_VERBOSE=1 run log_info "detail line"
    contains "[INFO] detail line" "$output"
    run log_warn "careful"
    contains "[WARN] careful" "$output"
    run log_error "broken"
    contains "[ERROR] broken" "$output"
    run log_note "edit config from Mainsail"
    [ "$output" = "    edit config from Mainsail" ]

    unset HELIX_INSTALL_VERBOSE
    HELIX_INSTALL_TTY=1 ui_detect
    log_info "early one"
    log_warn "${BOLD}early two${NC}"
    log_open "$BATS_TEST_TMPDIR/install.log"
    log_info "after open"
    run cat "$BATS_TEST_TMPDIR/install.log"
    [[ "${lines[0]}" =~ ^\[[0-9]{2}:[0-9]{2}:[0-9]{2}\]\ INFO\ early\ one$ ]] || fail "line 0: ${lines[0]}"
    [[ "${lines[1]}" =~ ^\[[0-9]{2}:[0-9]{2}:[0-9]{2}\]\ WARN\ early\ two$ ]] || fail "line 1: ${lines[1]}"
    [[ "${lines[2]}" =~ INFO\ after\ open$ ]] || fail "line 2: ${lines[2]}"
    log_warn "${BOLD}colored${NC} on screen"
    lacks $'\033' "$(cat "$BATS_TEST_TMPDIR/install.log")"
}

@test "terminal, color and UTF-8 are read from the environment" {
    local tty term nocolor want
    while read -r tty term nocolor want; do
        NO_COLOR="${nocolor#-}" TERM="$term" HELIX_INSTALL_TTY="$tty" ui_detect
        [ "$UI_TTY/$UI_COLOR/${CYAN:+cyan}" = "$want" ] ||
            fail "tty=$tty TERM=$term NO_COLOR=$nocolor: $UI_TTY/$UI_COLOR/${CYAN:+cyan}, want $want"
    done <<'EOF'
0 xterm-256color - 0/0/
1 dumb - 1/0/
1 xterm-256color 1 1/0/
1 xterm-256color - 1/256/cyan
1 vt100 - 1/16/cyan
EOF
    local all ctype lang utf8
    while IFS='|' read -r all ctype lang utf8; do
        LC_ALL="$all" LC_CTYPE="$ctype" LANG="$lang" ui_detect
        [ "$UI_UTF8" = "$utf8" ] || fail "LC_ALL=$all LC_CTYPE=$ctype LANG=$lang: $UI_UTF8"
    done <<'EOF'
||en_US.UTF-8|1
C||en_US.UTF-8|0
|C.utf8||1
|||0
EOF
}

_two_redraws() { step "Downloaded"; log_warn a; log_warn b; }
_two_title_step() { step "Starting HelixScreen" "Started HelixScreen"; step_done "100 MB"; }

@test "a terminal step spins, then resolves to the done title, in UTF-8 or ASCII" {
    local locale mark frame1 frame2
    while read -r locale mark frame1 frame2; do
        NO_COLOR=1 HELIX_INSTALL_TTY=1 LC_ALL="$locale" TERM=vt100 ui_detect
        run _two_title_step
        contains "Starting HelixScreen" "$output"
        contains "$mark Started HelixScreen" "$output"
        contains "100 MB" "$output"
        contains $'\r' "$output"
        [ "$locale" != C ] || lacks "✓" "$output"
        run _two_redraws
        contains "$frame1" "$output"
        contains "$frame2" "$output"
    done <<'EOF'
en_US.UTF-8 ✓ ⠋ ⠙
C ok | /
EOF
}

@test "run_logged: silent on success, everything logged, verbose echoes" {
    log_open "$BATS_TEST_TMPDIR/install.log"
    run run_logged sh -c 'echo to-stdout; echo to-stderr >&2'
    [ "$status" -eq 0 ]
    [ -z "$output" ]
    run_logged sh -c 'printf "partial-nonl"'
    log_warn "after"
    run cat "$BATS_TEST_TMPDIR/install.log"
    contains "to-stdout" "$output"
    contains "to-stderr" "$output"
    contains "RUN sh -c" "$output"
    grep -qx 'partial-nonl' "$BATS_TEST_TMPDIR/install.log" || fail "unterminated line ran into the next entry"
    HELIX_INSTALL_VERBOSE=1 run run_logged sh -c 'printf "a\nlast-nonl"'
    contains "last-nonl" "$output"
}

@test "run_logged failure: exit code, output tail and hint" {
    RUN_LOGGED_TAIL=2
    run run_logged sh -c 'for i in 1 2 3; do echo "line-$i"; done; printf "last-nonl"; exit 7'
    [ "$status" -eq 7 ]
    contains "failed (exit 7)" "$output"
    contains "sh -c" "$output"
    contains "line-3" "$output"
    contains "last-nonl" "$output"
    lacks "line-2" "$output"
    printf 'oops\n' > "$BATS_TEST_TMPDIR/out"
    run print_failure "thing" 5 "$BATS_TEST_TMPDIR/out" "try again"
    [ "$status" -eq 0 ]
    contains "thing failed (exit 5)" "$output"
    contains "oops" "$output"
    contains "try again" "$output"
}

@test "run_logged under set -e, in sh and busybox ash, and without mktemp" {
    local common="$WORKTREE_ROOT/scripts/lib/installer/common.sh" sh
    local prelude='set -e; . "$1"; HELIX_INSTALL_TTY=0 ui_detect; log_open "$2"; '
    for sh in sh "busybox ash"; do
        command -v ${sh%% *} >/dev/null || continue
        run $sh -c "$prelude"'run_logged sh -c "printf \"boom\nlast-nonl\"; exit 3"; echo after' _ "$common" "$BATS_TEST_TMPDIR/$$.log"
        [ "$status" -eq 3 ] || fail "$sh: exit $status"
        contains "failed (exit 3)" "$output"
        contains "boom" "$output"
        contains "last-nonl" "$output"
        lacks "after" "$output"
        grep -qx 'last-nonl' "$BATS_TEST_TMPDIR/$$.log" || fail "$sh: unterminated line"
    done
    : > "$BATS_TEST_TMPDIR/nomktemp.log"
    TMPDIR=/nonexistent run sh -c "$prelude"'INSTALL_LOG="$2"; run_logged sh -c "exit 3"; echo after' _ "$common" "$BATS_TEST_TMPDIR/nomktemp.log"
    lacks "after" "$output"
    [ "$(grep -c 'RUN sh -c' "$BATS_TEST_TMPDIR/nomktemp.log")" = 1 ] || fail "RUN not logged"
}

@test "banner: plain without a terminal, block art only with UTF-8" {
    . "$WORKTREE_ROOT/scripts/lib/installer/logo.sh"
    HELIX_INSTALL_TTY=0 ui_detect
    run print_banner v1.1.0-beta.4 beta
    [ "$output" = "HelixScreen installer v1.1.0-beta.4 (beta)" ]
    local locale art plain
    while read -r locale art; do
        HELIX_INSTALL_TTY=1 LC_ALL="$locale" TERM=xterm-256color ui_detect
        run print_banner v1.1.0-beta.4 beta
        plain=$(printf '%s' "$output" | sed 's/\x1b\[[0-9;]*m//g')
        contains "HelixScreen" "$plain"
        contains "v1.1.0-beta.4" "$plain"
        if printf '%s' "$output" | LC_ALL=C.UTF-8 grep -qP '[\x{2580}-\x{259F}]'; then got=art; else got=noart; fi
        [ "$got" = "$art" ] || fail "$locale: $got, want $art"
    done <<'EOF'
en_US.UTF-8 art
C noart
EOF
}

@test "logo pick: the terminal's reply picks kitty, sixel or text, and the cell size" {
    . "$WORKTREE_ROOT/scripts/lib/installer/logo.sh"
    local reply want term
    while IFS='|' read -r term reply want; do
        reply=$(printf '%b' "$reply")
        _LOGO_MODE="" _LOGO_CW="" _LOGO_CH=""
        case "$term" in
            -) _logo_pick "$reply" ;;
            *) local "${term%%=*}=${term#*=}"; export "${term%%=*}"; _logo_pick "$reply"; unset "${term%%=*}" ;;
        esac
        [ "$_LOGO_MODE ${_LOGO_CW}x$_LOGO_CH" = "$want" ] ||
            fail "$term $(printf '%q' "$reply"): $_LOGO_MODE ${_LOGO_CW}x$_LOGO_CH, want $want"
    done <<'EOF'
-|\033_Gi=31;OK\033\\\033[?62;4;22c|kitty 9x18
-|\033_Gi=31;EINVAL:bad\033\\\033[?62;22c|text 9x18
-|\033[?62;4;22c|sixel 9x18
-|\033[?62;22;4c|sixel 9x18
-|\033[?4;6c|sixel 9x18
-|\033[?64;1;2;6;22c|text 9x18
-|\033[?62;14;42c|text 9x18
-||text 9x18
LC_TERMINAL=iTerm2|\033[?62;4c|iterm 9x18
TERM_PROGRAM=iTerm.app||iterm 9x18
-|\033[6;20;10t\033[?62c|text 10x20
-|\033[6;x;10t\033[?62c|text 9x18
-|\033[6;0;0t|text 9x18
HELIX_INSTALL_LOGO=sixel|\033_Gi=31;OK\033\\|sixel 9x18
EOF
}

@test "banner: sixel and kitty images are unbroken, and never drawn without color" {
    . "$WORKTREE_ROOT/scripts/lib/installer/logo.sh"
    HELIX_INSTALL_TTY=1 LC_ALL=en_US.UTF-8 TERM=xterm-256color ui_detect
    HELIX_INSTALL_LOGO=sixel run print_banner v1.1.0-beta.4 beta
    contains $'\033P0;1;0q' "$output"
    # 193px at the 9px default cell is 22 columns, plus the indent and gap.
    [[ "$output" == *$'\033[27C'*Helix* ]] || fail "logotype not at column 27"
    contains "v1.1.0-beta.4" "$output"
    img=${output#*$'\033P0;1;0q'}; img=${img%%$'\033\\'*}
    [[ "$img" != *$'\n'* ]] || fail "$img"
    HELIX_INSTALL_LOGO=kitty run print_banner v1 beta
    contains $'\033_Ga=T,f=100,r=10,C=1,q=2,m=' "$output"
    # The payload is wrapped in logo.sh; a newline inside it would move the cursor.
    img=${output#*$'\033_Ga=T'}; img=${img%$'\033_Gm=0;'*}
    [[ "$img" != *$'\n'* ]] || fail "$img"
    NO_COLOR=1 ui_detect
    HELIX_INSTALL_LOGO=kitty run print_banner v1 beta
    lacks $'\033_G' "$output"
    contains "HelixScreen" "$output"
}

@test "the install log lands in printer_data/logs, keeping one old run" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home"; mkdir -p "$KLIPPER_HOME/printer_data/config"
    INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    local run dest="$KLIPPER_HOME/printer_data/logs/helixscreen-install.log"
    for run in first second; do
        log_open "$BATS_TEST_TMPDIR/$run.log"; log_warn "$run run"
        finalize_install_log
    done
    grep -q "second run" "$dest"
    grep -q "first run" "$dest.1"
    [ ! -e "$INSTALL_DIR/logs" ] || fail "fell back to the install dir"
}

@test "on a bare host the log stays outside the payload, in the platform's state root" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/nohome"; INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    STATE_DIR="" STATE_ROOT=""
    mkdir -p "$INSTALL_DIR"
    log_open "$BATS_TEST_TMPDIR/one.log"; log_warn "first run"
    finalize_install_log
    log_open "$BATS_TEST_TMPDIR/two.log"; log_warn "second run"
    finalize_install_log
    dest=$(install_log_dest)
    case "$dest" in "$INSTALL_DIR"/*) fail "log inside the payload: $dest" ;; esac
    # An update's atomic swap: the payload is moved aside and later deleted.
    mv "$INSTALL_DIR" "$INSTALL_DIR.old"; mkdir -p "$INSTALL_DIR"; rm -rf "$INSTALL_DIR.old"
    grep -q "second run" "$dest" || fail "this run's log was lost"
    grep -q "first run" "$dest.1" || fail "the previous run's log was lost"

    local dir sdir sroot want
    while IFS='|' read -r dir sdir sroot want; do
        INSTALL_DIR="$dir" STATE_DIR="$sdir" STATE_ROOT="$sroot"
        [ "$(install_log_dest)" = "$want/logs/helixscreen-install.log" ] || fail "$dir: $(install_log_dest)"
    done <<'EOF'
/mnt/UDISK/helixscreen|/mnt/UDISK/helixscreen-state||/mnt/UDISK/helixscreen-state
/opt/helixscreen||/data/.helixscreen|/data/.helixscreen
/usr/data/helixscreen|||/usr/data/helixscreen-state
/opt/helixscreen|||/opt/.helixscreen
EOF
}

@test "finalize_install_log twice does not rotate this run's own log away" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home"; mkdir -p "$KLIPPER_HOME/printer_data/logs"
    log_open "$BATS_TEST_TMPDIR/install.log"; log_warn "this run"
    finalize_install_log
    finalize_install_log
    grep -q "this run" "$KLIPPER_HOME/printer_data/logs/helixscreen-install.log"
    [ ! -e "$KLIPPER_HOME/printer_data/logs/helixscreen-install.log.1" ] || fail "rotated its own log"
}

@test "finalize_install_log appends to a destination the caller is writing stderr to" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home"; mkdir -p "$KLIPPER_HOME/printer_data/logs"
    dest="$KLIPPER_HOME/printer_data/logs/helixscreen-install.log"
    echo "caller output" > "$dest"
    log_open "$BATS_TEST_TMPDIR/install.log"; log_note "this run"
    finalize_install_log 2>>"$dest"
    grep -q "caller output" "$dest" || fail "the caller's file was replaced"
    grep -q "this run" "$dest" || fail "this run's log was not appended"
    [ ! -e "$dest.1" ] || fail "the caller's file was rotated"
}

# Every installer module, as install-dev.sh sources them. main.sh arms the
# installer's own traps at source time; bats' are put back over them.
_source_installer() {
    local lib="$WORKTREE_ROOT/scripts/lib/installer" m bats_traps
    bats_traps="$(trap -p EXIT INT TERM)"
    for m in $(sed -n 's|^ *\. "\$LIB_DIR/\([a-z_]*\)\.sh".*|\1|p' "$WORKTREE_ROOT/scripts/install-dev.sh"); do
        . "$lib/$m.sh"
    done
    trap - ERR EXIT HUP INT TERM
    eval "$bats_traps"
}

# Run apply_install with every installer function it calls stubbed out, so
# only the step layer and the plan's own decisions act. Arguments are
# assignments applied after sourcing. Sets COUNTED to steps closed / planned.
_count_apply_install_steps() {
    _source_installer
    update_mode=false clean_mode=false local_tarball=""
    [ $# -eq 0 ] || export "$@"
    local fn
    for fn in $(declare -f apply_install install_libraries_step download_step | grep -oE '[a-z_][a-z0-9_]*' | sort -u); do
        case "$fn" in apply_install|install_libraries_step|download_step|step|step_done|step_skip|step_fail|plan_*|_is_self_update) continue ;; esac
        [ "$(type -t "$fn")" = function ] && eval "$fn() { :; }"
    done
    platform=pi; version=v1.2.3; TMP_DIR="$BATS_TEST_TMPDIR/none"
    HELIX_INSTALL_TTY=0 ui_detect
    plan_count_steps
    step "Checked system"; step_done
    apply_install >/dev/null 2>&1
    COUNTED="$STEP_NUM/$STEP_TOTAL"
}

@test "apply_install closes exactly the steps the plan counted" {
    local want args
    while read -r want args; do
        STEP_NUM=0
        _count_apply_install_steps $args
        [ "$COUNTED" = "$want" ] || fail "${args:-fresh}: closed/counted $COUNTED, want $want"
        unset MISSING_RUNTIME_DEPS COMPETING_UIS_FOUND HOST_SERVICE_MECHANISM
    done <<'EOF'
6/6
6/6 update_mode=true
8/8 MISSING_RUNTIME_DEPS=libgles2 COMPETING_UIS_FOUND=KlipperScreen
6/6 HOST_SERVICE_MECHANISM=mod-managed
EOF
}

@test "apply_install marks what it stops and removes, and a self-update stops nothing" {
    mkdir -p "$BATS_TEST_TMPDIR/opt/helixscreen"
    _count_apply_install_steps update_mode=true clean_mode=true \
        COMPETING_UIS_FOUND=KlipperScreen INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    contains HelixScreen "${INSTALL_STOPPED:-}"
    contains KlipperScreen "${INSTALL_STOPPED:-}"
    [ "${INSTALL_REMOVED_OLD:-}" = 1 ] || fail "--clean not marked"
    unset COMPETING_UIS_FOUND clean_mode INSTALL_STOPPED INSTALL_REMOVED_OLD
    _count_apply_install_steps update_mode=true HELIX_SELF_UPDATE=1 \
        INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    lacks HelixScreen "${INSTALL_STOPPED:-}"
}

# Failures under main.sh's real traps. $1 is the shell; $2 runs after the
# confirm point with step 5 of 6 next, and is expected to end the run.
_fail_under_traps() {
    local shell=$1 body=$2
    mkdir -p "$BATS_TEST_TMPDIR/home/printer_data/logs"
    run $shell -c '. "$1/common.sh"; . "$1/main.sh"; HELIX_INSTALL_TTY=0 ui_detect
        KLIPPER_HOME="$2/home"; TMP_DIR="$2/helixscreen-install"; mkdir -p "$TMP_DIR"
        HELIX_CONFIRMED=1; log_open "$TMP_DIR/install.log"; STEP_TOTAL=6; STEP_NUM=4
        '"$body" _ "$WORKTREE_ROOT/scripts/lib/installer" "$BATS_TEST_TMPDIR"
}

LOG_DEST_REL=home/printer_data/logs/helixscreen-install.log

@test "a failed run says FAILED, what state the printer is in, and where the log is" {
    local body want old="$BATS_TEST_TMPDIR/helixscreen.old"
    mkdir -p "$old"
    while IFS='|' read -r body want; do
        rm -rf "$BATS_TEST_TMPDIR/home"
        _fail_under_traps bash "$body; log_error boom; exit 1"
        [ "$status" -eq 1 ] || fail "$body: exit $status"
        contains "Full log: $BATS_TEST_TMPDIR/$LOG_DEST_REL" "$output"
        grep -q boom "$BATS_TEST_TMPDIR/$LOG_DEST_REL" || fail "$body: log not kept"
        [ ! -d "$BATS_TEST_TMPDIR/helixscreen-install" ] || fail "$body: scratch dir left behind"
        if [ -z "$want" ]; then
            lacks "re-run the installer" "$output"
            lacks "Nothing on your printer" "$output"
        else
            contains "${want//OLD/$old}" "$output"
            [[ "$want" == Nothing* ]] || lacks "Nothing on your printer was changed" "$output"
        fi
    done <<'EOF'
step "Installed files"|Nothing on your printer was changed after this step.
INSTALL_STOPPED=KlipperScreen; step "Installed files"|KlipperScreen was stopped; re-run the installer to finish.
INSTALL_STOPPED="HelixScreen KlipperScreen"; step "Installed files"|HelixScreen and KlipperScreen were stopped; re-run the installer to finish.
INSTALL_REMOVED_OLD=1; step "Installed files"|The old install was removed; re-run the installer to finish.
INSTALL_SWAPPED=swapped; step "Set up service"|The new install is in place but not set up; re-run the installer to finish.
INSTALL_SWAPPED=swapped INSTALL_BACKUP="$2/helixscreen.old" INSTALL_STOPPED=HelixScreen; step "Set up service"|The new install is in place but not set up; the previous one is kept at OLD. Re-run the installer to finish.
INSTALL_DIR=/opt/helixscreen INSTALL_SWAPPED=in-place; step "Installed files"|HelixScreen at /opt/helixscreen was partly replaced; re-run the installer to finish.
INSTALL_SWAPPED=swapped INSTALL_BACKUP="$2/helixscreen.old" STEP_NUM=5; step "Starting HelixScreen" "Started HelixScreen"|the previous one is kept at OLD
INSTALL_SWAPPED=swapped INSTALL_COMPLETE=1|
EOF
    # A backup that is gone was put back.
    rm -rf "$old"
    _fail_under_traps bash 'INSTALL_BACKUP="$2/helixscreen.old" INSTALL_STOPPED=HelixScreen; step "Installed files"; exit 1'
    contains "[5/6] Installed files ... FAILED" "$output"
    contains "The previous install was put back; HelixScreen was stopped; re-run the installer to finish." "$output"
}

@test "an interrupt under the installer's traps resolves the step and keeps the log" {
    command -v busybox >/dev/null || skip "no busybox"
    _fail_under_traps "busybox ash" 'STEP_NUM=2; step Downloaded; kill -INT $$; sleep 1; echo AFTER'
    [ "$status" -eq 130 ]
    contains "[3/6] Downloaded ... FAILED (interrupted)" "$output"
    contains "Full log:" "$output"
    lacks AFTER "$output"
    grep -q "FAIL Downloaded (interrupted)" "$BATS_TEST_TMPDIR/$LOG_DEST_REL"
}

# An SSH drop: the terminal is gone (writes fail), then HUP arrives.
_hup_with_dead_terminal() { # shell
    _fail_under_traps "$1" 'set -eu; STEP_NUM=2; step Downloaded
        exec 2>/dev/full 1>/dev/full; kill -HUP $$; sleep 1'
}

@test "a hangup with the terminal gone still keeps the log and cleans up (busybox ash, dash)" {
    command -v busybox >/dev/null && command -v dash >/dev/null || skip "needs busybox and dash"
    local shell
    for shell in "busybox ash" dash; do
        rm -rf "$BATS_TEST_TMPDIR/home"
        _hup_with_dead_terminal "$shell"
        [ "$status" -eq 129 ] || fail "$shell: exit status $status, wanted 129"
        grep -q "FAIL Downloaded (interrupted)" "$BATS_TEST_TMPDIR/$LOG_DEST_REL" || fail "$shell: log not kept"
        [ ! -d "$BATS_TEST_TMPDIR/helixscreen-install" ] || fail "$shell: scratch dir left behind"
    done
}

@test "bash's ERR handler keeps the log before it removes the scratch dir" {
    mkdir -p "$BATS_TEST_TMPDIR/home/printer_data/logs"
    run bash -c '. "$1/common.sh"; . "$1/main.sh"; HELIX_INSTALL_TTY=0 ui_detect
        KLIPPER_HOME="$2/home"; INSTALL_DIR="$2/opt/helixscreen"
        TMP_DIR="$2/helixscreen-install"; mkdir -p "$TMP_DIR"; CLEANUP_TMP=true
        HELIX_CONFIRMED=1; log_open "$TMP_DIR/install.log"; log_warn "before the error"
        false' _ "$WORKTREE_ROOT/scripts/lib/installer" "$BATS_TEST_TMPDIR"
    [ "$status" -ne 0 ]
    grep -q "before the error" "$BATS_TEST_TMPDIR/$LOG_DEST_REL" || fail "log lost"
    contains "Full log: $BATS_TEST_TMPDIR/$LOG_DEST_REL" "$output"
}

@test "summary names config, updates, disabled UI, KIAUH and log only when they apply" {
    _source_installer
    HELIX_INSTALL_TTY=0 LC_ALL=C ui_detect
    INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    find_moonraker_conf() { echo "${conf:-}"; }
    unset HELIX_CONFIG_EDITABLE COMPETING_UIS_FOUND KIAUH_EXT_ADDED
    run print_summary v1.2.3
    contains "Config     $INSTALL_DIR/config" "$output"
    contains "Updates    re-run with --update" "$output"
    lacks "Disabled" "$output"
    lacks "KIAUH" "$output"
    lacks "editable" "$output"

    HOME="$BATS_TEST_TMPDIR/home"; KLIPPER_HOME="$HOME"
    conf="$HOME/printer_data/config/moonraker.conf"; mkdir -p "${conf%/*}/helixscreen"
    printf '[update_manager helixscreen]\ntype: web\n' > "$conf"
    R2_CHANNEL=beta HOST_SERVICE_MECHANISM=systemd
    HELIX_CONFIG_EDITABLE="$HOME/printer_data/config/helixscreen"
    COMPETING_UIS_FOUND=KlipperScreen KIAUH_EXT_ADDED=1
    INSTALL_LOG_KEPT="$HOME/printer_data/logs/helixscreen-install.log"
    run print_summary v1.1.0-beta.4
    contains "HelixScreen v1.1.0-beta.4 is running (beta channel)." "$output"
    contains "Config     ~/printer_data/config/helixscreen  (editable in Mainsail/Fluidd)" "$output"
    contains "Updates    Mainsail/Fluidd update manager, or re-run with --update" "$output"
    contains "Disabled   KlipperScreen  (re-enabled by --uninstall)" "$output"
    contains "KIAUH      restart KIAUH to see the HelixScreen extension" "$output"
    contains "Log        ~/printer_data/logs/helixscreen-install.log" "$output"
}
