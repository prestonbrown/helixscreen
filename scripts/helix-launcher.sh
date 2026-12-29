#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# helix-launcher.sh - Launch HelixScreen with watchdog supervision
#
# When watchdog is available (embedded targets), it manages the splash screen
# lifecycle and provides crash recovery. Otherwise, launches helix-screen directly.
#
# NOTE: Written for POSIX sh compatibility (no bash arrays) to work on AD5M BusyBox.
#
# Usage:
#   ./helix-launcher.sh [options]
#
# Launcher-specific options:
#   --debug              Enable debug-level logging (-vv)
#   --log-level=<level>  Log level: trace, debug, info, warn, error, critical, off
#   --log-dest=<dest>    Log destination: auto, journal, syslog, file, console
#   --log-file=<path>    Log file path (when --log-dest=file)
#   --print-env NAME     Print NAME as the env-file read resolves it and exit
#                       (query mode for callers that launch this script later;
#                       no display side effects, no daemon)
#
# Environment variables:
#   HELIX_DATA_DIR=<d>   Override asset directory (ui_xml/, assets/, config/)
#   HELIX_LOG_LEVEL=<l>  Log level (preferred over HELIX_DEBUG)
#   HELIX_DEBUG=1        Same as --debug (legacy, use HELIX_LOG_LEVEL instead)
#   HELIX_LOG_DEST=<d>   Same as --log-dest (auto|journal|syslog|file|console)
#   HELIX_LOG_FILE=<f>   Same as --log-file
#
# Exported to helix-screen, never read from the environment
# (prestonbrown/helixscreen#1712): HELIX_ENV_FILE_REFUSED (whole-file
# refusal: "kind|detail|expected|path") and HELIX_ENV_LINES_SKIPPED
# ("label:reason" entries joined by '|', capped). The app turns them into
# startup notifications; see docs/devel/ENVIRONMENT_VARIABLES.md.
#
# HELIX_LAUNCHER_PID is likewise exported, never read: it marks the processes
# this launcher started so its exit sweep stops only those.
#
# All other options are passed through to helix-screen.
#
# Logging behavior:
#   - Destination defaults to "auto", which helix-screen resolves with
#     detect_best_target(): systemd journal when /run/systemd/journal/socket
#     exists, otherwise syslog on Linux, console only on macOS. Auto NEVER
#     resolves to a file.
#   - Most embedded targets therefore do not use auto: their platform hook
#     exports HELIX_LOG_DEST=file + HELIX_LOG_FILE from platform_pre_start,
#     which this script reads (after sourcing the hooks) and forwards.
#   - An interactive run additionally gets a stdout console sink on top of the
#     resolved target, because stdout is a TTY — the target itself is unchanged.
#   - Use --log-dest=file --log-file=/path for explicit file logging
#
# Installation:
#   Copy to /opt/helixscreen/bin/ or similar
#   Make executable: chmod +x helix-launcher.sh
#   Use with systemd service: config/helixscreen.service

set -e

# MemTotal in kB from HELIX_MEMINFO_FILE (/proc/meminfo); prints nothing when
# it is unreadable or not a number, so callers never act on a guess.
helix_mem_total_kb() {
    _hmt=$(awk '/^MemTotal:/ { print $2; exit }' "${HELIX_MEMINFO_FILE:-/proc/meminfo}" 2>/dev/null) ||
        _hmt=""
    case "$_hmt" in
        '' | *[!0-9]*) ;;
        *) echo "$_hmt" ;;
    esac
    unset _hmt
}

# The oom_score_adj helix-screen takes on a board it shares with Klipper, for a
# board of MemTotal $1 kB. Below HELIX_CONSTRAINED_MEM_KB (512 MB) the UI is a
# real share of memory and killing it relieves real exhaustion, so it volunteers
# first (+300). On a larger board it is a few percent of RAM, and an OOM kill
# there is usually a high-order allocation that killing a 30 MB process cannot
# satisfy (#2259), so it takes +100 instead. The kernel adds adj/1000 of RAM to
# a process's resident size when it picks a victim: on a ~1 GB board +100 makes
# a 30 MB helix-screen count as about 130 MB, behind a 150 MB Moonraker but
# ahead of a 90 MB Klipper, which must outlive the UI because it cannot restart
# mid-print. Unknown RAM keeps +300.
helix_default_oom_score_adj() {
    if [ -n "$1" ] && [ "$1" -ge "${HELIX_CONSTRAINED_MEM_KB:-524288}" ]; then
        echo 100
    else
        echo 300
    fi
}

# Co-hosted-with-Klipper detection — used below (just before exec) to decide
# whether to nice the UI down and hand helix-screen a higher OOM score. Defined
# here, called late, so platform hooks and the init script's
# platform_wait_for_services have had time to bring Klipper / Moonraker up
# before we look for them.
#
# Reads /proc/<pid>/cmdline directly instead of shelling out to pgrep. pgrep is
# absent entirely on some BusyBox rootfs — Forge-X on the AD5M ships none — and
# where BusyBox does provide it, `-f` matching is unreliable. A socket probe
# alone is not enough either: Forge-X's klippy socket is /tmp/uds and its
# Moonraker has none, so the socket checks below are only a fallback.
#
# Reading the files also avoids the pgrep self-match trap: nothing is spawned
# with the search pattern on its own command line.
#
# HELIX_PROC_ROOT exists so the tests can point the scan at a fixture tree.
: "${HELIX_PROC_ROOT:=/proc}"
helix_klipper_co_hosted() {
    # Patterns are deliberately narrow. A bare *moonraker* would also match a
    # standalone kiosk started as `helix-screen --moonraker ws://host:7125`,
    # which is precisely the not-co-hosted case that must stay at nice 0.
    # rusticc and moonruster are RustiCC's Klipper and Moonraker on the CC1.
    #
    # One read of every process: a fork for each costs seconds of start-up on a slow
    # board. argv is NUL-separated, so folding NUL to a space keeps words apart between
    # processes too. A process that exits mid-scan is not an error.
    _hkc_cmds=$(cat "$HELIX_PROC_ROOT"/[0-9]*/cmdline 2>/dev/null | tr '\0' ' ')
    case " ${_hkc_cmds} " in
        *klippy.py*|*moonraker.py*|*moonraker-env*|*" -m moonraker"*|\
        */rusticc" "*|*" rusticc "*|*/moonruster" "*|*" moonruster "*)
            unset _hkc_cmds
            return 0
            ;;
    esac
    unset _hkc_cmds

    # Fallback for hosts where /proc is unreadable or Klipper lives in another
    # PID namespace. /tmp/uds is Forge-X's klippy socket on the AD5M.
    [ -S /tmp/klippy_uds ]      && return 0
    [ -S /tmp/moonraker.sock ]  && return 0
    [ -S /run/moonraker.sock ]  && return 0
    [ -S /tmp/uds ]             && return 0
    return 1
}

# Log function. Defined before the first log site so every launcher line,
# including the env-file parse warnings below, gets the same treatment.
#
# Uses stderr to avoid polluting stdout which could be captured unexpectedly.
#
# Every line is stamped with wall-clock time. launcher.log is the only record
# of the wrapper's own output and of crash stderr (glibc aborts,
# std::terminate); spdlog is already dead by then, so none of that reaches the
# app log. Without a timestamp its lines cannot be correlated to anything else
# on the machine (a Klipper macro, a print, a calibration run). The format is
# deliberately plain
# `date` with %Y-%m-%d %H:%M:%S — the BusyBox date on AD5M/K1/CC1/SonicPad has
# no -I / --rfc-3339 / %N. If date is missing entirely, log without the stamp
# rather than aborting the launcher under `set -e`.
log() {
    _log_ts=$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || true)
    if [ -n "$_log_ts" ]; then
        echo "[$_log_ts] [helix-launcher] $*" >&2
    else
        echo "[helix-launcher] $*" >&2
    fi
}

# Determine script and binary locations
# Use $0 instead of BASH_SOURCE for POSIX compatibility
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

# Support installed and development layouts
# Installed: launcher is in bin/ alongside binaries
# Development: launcher in scripts/, binaries in build/bin/
if [ -x "${SCRIPT_DIR}/helix-screen" ]; then
    # Installed: binaries in same directory as launcher (bin/)
    BIN_DIR="${SCRIPT_DIR}"
elif [ -x "${SCRIPT_DIR}/../build/bin/helix-screen" ]; then
    # Development: launcher in scripts/, binaries in build/bin/
    BIN_DIR="${SCRIPT_DIR}/../build/bin"
else
    echo "Error: Cannot find helix-screen binary" >&2
    echo "Looked in: ${SCRIPT_DIR} and ${SCRIPT_DIR}/../build/bin" >&2
    exit 1
fi

# Derive the install root (parent of bin/)
INSTALL_DIR="$(cd "${BIN_DIR}/.." && pwd)"

# Source environment configuration file if present.
# Supports both installed (/etc/helixscreen/) and deployed (config/) locations.
# Variables already set in the environment take precedence — the env file only
# provides defaults for unset variables.
#
# One implementation, called by this launcher's own startup below and by the
# --print-env query above it: any caller that needs the launcher's resolution
# for a variable before exec'ing this script asks for it here rather than
# forking a second parser of helixscreen.env (prestonbrown/helixscreen#1634).
#
# Values are literal text, never shell code: one pair of matching surrounding
# quotes is stripped, and $VAR, $(...) and backticks stay as typed. Only the
# keys helix_env_key_allowed accepts are exported, because this file reaches
# the environment of root on every SysV firmware device and a key like
# LD_PRELOAD or PATH, or a HELIX_* key a platform hook runs as a program,
# would still be code execution.
#
# Trust gate, as defence in depth under that: the file is read only when it is
# owned by root or by this launcher's own user, with no group or world write
# bit. One more owner is trusted: the owner of the directory a symlinked env
# file resolves into, when that directory has no group or world write bit, the
# link sits in a directory owned by root or this user with none either, and
# the link points straight at the file rather than through another link. That
# is the printer_data layout, where the file must stay editable from Mainsail
# and Fluidd: Moonraker saves an edit as its own user (lava on the Snapmaker
# U1) while the launcher runs as root, and only root or this user could have
# aimed the link there. A file with a trusted owner whose only fault is a
# write bit is repaired to 0644 in place and loaded: web updates and deploys
# ship the file without pinning it, and refusing there would blank settings
# on every update. A refused file is skipped with a warning, and startup
# continues on built-in defaults: the env file only ever supplies defaults,
# and a display that must come up beats a config file. A file whose owner or
# mode cannot be read is refused for the same reason - unverifiable is not
# trusted.
#
# Both stat spellings dereference symlinks (-L): on the per-file installs the
# env file is a symlink into printer_data/config, and stat without -L reports
# the link itself, always mode 777, which the write-bit mask below would refuse
# on every boot. -c is the GNU/BusyBox spelling (the same form every installer
# platform probe uses on the devices we ship to); BSD stat (macOS dev runs) is
# tried second, %p because the file type bits it includes do not intersect the
# write-bit mask below. A BusyBox built without the stat applet (Forge-X on
# the AD5M) answers from ls instead, through helix_ls_stat.
helix_env_stat() {
    stat -L -c '%u %a' "$1" 2>/dev/null && return 0
    stat -L -f '%u %p' "$1" 2>/dev/null && return 0
    _hes_ls=$(helix_ls_stat "$1")
    [ -n "$_hes_ls" ] && echo "${_hes_ls% *}"
    unset _hes_ls
    return 0
}

# Hard-link count (st_nlink) of an existing path, for the log-file gate.
helix_env_nlink() {
    stat -L -c '%h' "$1" 2>/dev/null && return 0
    stat -L -f '%l' "$1" 2>/dev/null && return 0
    _hes_ls=$(helix_ls_stat "$1")
    [ -n "$_hes_ls" ] && echo "${_hes_ls##* }"
    unset _hes_ls
    return 0
}

# "UID MODE NLINK" of a path, symlinks followed, read from `ls -lnLd` for a
# system with no stat at all: MODE is octal the way GNU stat's %a prints it,
# setuid/setgid/sticky included. Prints nothing when the listing does not
# parse, so callers refuse exactly as they do when stat fails. A trailing
# ACL/SELinux marker (+ . @) after the permission letters is accepted.
helix_ls_stat() {
    _hls_line=$(ls -lnLd "$1" 2>/dev/null) || _hls_line=""
    read -r _hls_perm _hls_nlink _hls_uid _hls_rest <<EOF
$_hls_line
EOF
    _hls_out=""
    case "$_hls_perm" in
        ?[r-][w-][xsS-][r-][w-][xsS-][r-][w-][xtT-] | ?[r-][w-][xsS-][r-][w-][xsS-][r-][w-][xtT-][.+@])
            case "$_hls_nlink$_hls_uid" in
                *[!0-9]*) ;;
                *)
                    if [ -n "$_hls_nlink" ] && [ -n "$_hls_uid" ]; then
                        _hls_p="${_hls_perm#?}"
                        _hls_mode=0
                        for _hls_bit in 256 128 64 32 16 8 4 2 1; do
                            _hls_c="${_hls_p%"${_hls_p#?}"}"
                            _hls_p="${_hls_p#?}"
                            case "$_hls_c" in
                                r | w | x | s | t) _hls_mode=$((_hls_mode + _hls_bit)) ;;
                            esac
                            case "$_hls_bit$_hls_c" in
                                64s | 64S) _hls_mode=$((_hls_mode + 2048)) ;;
                                8s | 8S) _hls_mode=$((_hls_mode + 1024)) ;;
                                1t | 1T) _hls_mode=$((_hls_mode + 512)) ;;
                            esac
                        done
                        _hls_out="$_hls_uid $(printf '%o' "$_hls_mode") $_hls_nlink"
                    fi
                    ;;
            esac
            ;;
    esac
    [ -n "$_hls_out" ] && echo "$_hls_out"
    unset _hls_line _hls_perm _hls_nlink _hls_uid _hls_rest _hls_out _hls_p \
        _hls_mode _hls_bit _hls_c
    return 0
}

# Keys the env file may set: exactly the settings it is meant to carry - every
# key config/helixscreen.env names (a bats lint keeps the two in step), the
# env-file settings the user docs list, the keys deploys and the init script
# write or query, the glibc knobs the heap-diagnostic and arena blocks
# document as overrides, and the launcher and app knobs docs/devel tells
# users to set here (HELIX_OOM_SCORE_ADJ, HELIX_BOOT_RESPAWN_*,
# HELIX_LOG_RING_LINES, HELIX_TOUCH_CAL_DEBOUNCE), and the display, screensaver
# and sound tunables docs/devel/ENVIRONMENT_VARIABLES.md documents for a device
# (each a number or a word the app range-checks itself). A positive list on purpose: directory keys such as
# HELIX_DATA_DIR (the app chdirs there and dlopens plugins from it) and
# HELIX_CONFIG_DIR stay off it, as does every other name (LD_*, PATH, IFS,
# HOME, SHELL, ENV, BASH_ENV, PYTHON*, ...).
helix_env_key_allowed() {
    case "$1" in
        HELIX_ALSA_DEVICE | HELIX_ALSA_KEEPALIVE | HELIX_AUTO_QUIT_MS | HELIX_AUTO_SCREENSHOT | \
            HELIX_BACKLIGHT_DEVICE | HELIX_BED_MESH_2D | HELIX_BOOT_RESPAWN_DELAY | \
            HELIX_BOOT_RESPAWN_MAX | HELIX_BOOT_RESPAWN_WINDOW | \
            HELIX_COLOR_SWAP_RB | HELIX_DEBUG | \
            HELIX_DEBUG_TOUCH | HELIX_DEBUG_TOUCHES | HELIX_DIAGNOSTIC_UPLOADS | \
            HELIX_DISABLE_AUTO_UPDATES | HELIX_DISPLAY_BACKEND | \
            HELIX_DISPLAY_ROTATION | HELIX_DPI | HELIX_DRM_DEVICE | \
            HELIX_EGL_PARTIAL_UPLOAD | HELIX_EGL_VSYNC | HELIX_EGL_XRGB | \
            HELIX_FB_DEVICE | HELIX_FBDEV_VSYNC | HELIX_FIRMWARE_MANAGED | HELIX_GCODE_MODE | HELIX_GLASS | \
            HELIX_HANG_THRESHOLD_SEC | \
            HELIX_IMAGE_CACHE_KB | HELIX_KEY_DEPTH | HELIX_LOOP_MIN_SLEEP_MS | \
            HELIX_GCODE_STREAMING | HELIX_KEYBOARD_DEVICE | HELIX_LOG_DEST | \
            HELIX_LOG_FILE | HELIX_LOG_LEVEL | HELIX_LOG_RING_LINES | HELIX_MOUSE_DEVICE | \
            HELIX_NICE | HELIX_NO_SPLASH | HELIX_OOM_SCORE_ADJ | HELIX_PWM_MIN_NOTE_MS | \
            HELIX_PWM_SOUND | HELIX_REFR_PERIOD_MS | HELIX_REFR_PERIOD_SCOPE | HELIX_REMOTE_CONTROL | \
            HELIX_REMOTE_HTTP_TOKEN | HELIX_REMOTE_SOCKET | \
            HELIX_REQUIRE_POINTER | HELIX_SCREEN_SIZE | HELIX_SCREENSAVER_BUDGET_PCT | \
            HELIX_SCREENSAVER_LEVEL | HELIX_SCREENSAVER_NOW | HELIX_SCREENSAVER_REFR_PERIOD_MS | \
            HELIX_SCROLL_GUARD | \
            HELIX_SCROLL_GUARD_COOLDOWN_MS | HELIX_SKIP_SPLASH | HELIX_SSAO | \
            HELIX_THEME | HELIX_TOUCH_CAL_DEBOUNCE | HELIX_TOUCH_CALIBRATE | HELIX_TOUCH_DEVICE | \
            HELIX_TOUCH_REFR_PERIOD_MS | HELIX_TOUCH_MAX_X | HELIX_TOUCH_MAX_Y | HELIX_TOUCH_MIN_X | \
            HELIX_TOUCH_MIN_Y | HELIX_TOUCH_SWAP_AXES | HELIX_USB_AUTOMOUNT | \
            K1_CREALITY_BACKEND_ENABLED | \
            MALLOC_ARENA_MAX | MALLOC_CHECK_ | MALLOC_PERTURB_ | \
            MOONRAKER_HOST | MOONRAKER_PORT)
            return 0
            ;;
    esac
    return 1
}

# Why KEY's literal VALUE is refused, printed; nothing (and status 1) when it
# is fine. Shell syntax is refused for every key: the file does not run it,
# and exporting it as text would turn a line like `$(openssl rand -hex 16)`
# into a secret anyone can read here. The per-key rules cover values root acts
# on: the launcher splices HELIX_DPI, HELIX_LOG_*, and HELIX_REMOTE_SOCKET
# unquoted into the app's command line, the app writes the log file as root
# (and echoes other settings into it, so a log aimed at a script is code), and
# ALSA's file plugin popen()s a `|cmd` target.
helix_env_value_refusal() {
    case "$2" in
        *'$('* | *'`'* | *'${'* | *'$'[A-Za-z_]*)
            echo "holds shell syntax (\$VAR, \$(...), \${...} or a backtick), which this file does not run - write the final value itself"
            return 0
            ;;
    esac
    case "$1" in
        HELIX_DPI | HELIX_LOG_DEST | HELIX_LOG_FILE | HELIX_LOG_LEVEL | HELIX_REMOTE_SOCKET)
            case "$2" in
                *[' 	*?[']*)
                    echo "may not contain whitespace or * ? ["
                    return 0
                    ;;
            esac
            ;;
    esac
    case "$1" in
        HELIX_LOG_FILE)
            helix_env_log_file_ok "$2" && return 1
            echo "must be a *.log file under /tmp/, /var/log/ or ${INSTALL_DIR:-the install dir}/, with no .. and not a symlink"
            return 0
            ;;
        HELIX_REMOTE_SOCKET)
            case "$2" in
                */../* | */.. | */./*) ;;
                /tmp/?* | /run/?*) return 1 ;;
            esac
            echo "must be a path under /tmp/ or /run/ with no .."
            return 0
            ;;
        HELIX_NICE)
            helix_env_uint_in "$2" 0 19 && return 1
            echo "must be 0-19 (a negative nice would let the UI starve Klipper)"
            return 0
            ;;
        HELIX_IMAGE_CACHE_KB)
            helix_env_uint_in "$2" 0 65536 && return 1
            echo "must be 0-65536 (KB of decoded images held in RAM; the app takes any size it is given)"
            return 0
            ;;
        HELIX_OOM_SCORE_ADJ)
            helix_env_uint_in "$2" 0 1000 && return 1
            echo "must be 0-1000 (a negative score would have the OOM killer take Klipper before the UI)"
            return 0
            ;;
        HELIX_BOOT_RESPAWN_MAX)
            helix_env_uint_in "$2" 0 10 && return 1
            echo "must be 0-10 (0 turns the boot respawn off)"
            return 0
            ;;
        HELIX_BOOT_RESPAWN_WINDOW)
            helix_env_uint_in "$2" 0 300 && return 1
            echo "must be 0-300 seconds"
            return 0
            ;;
        HELIX_BOOT_RESPAWN_DELAY)
            helix_env_uint_in "$2" 0 60 && return 1
            echo "must be 0-60 seconds"
            return 0
            ;;
        HELIX_LOG_RING_LINES)
            helix_env_uint_in "$2" 1 100000 && return 1
            echo "must be 1-100000 lines"
            return 0
            ;;
        HELIX_TOUCH_CAL_DEBOUNCE)
            helix_env_uint_in "$2" 0 1 && return 1
            echo "must be 0 or 1"
            return 0
            ;;
        HELIX_PWM_SOUND)
            case "$2" in
                *[!0-9:]* | *:*:* | :* | *:) ;;
                *:*) return 1 ;;
            esac
            echo "must be <chip>:<channel>, e.g. 0:0"
            return 0
            ;;
        HELIX_ALSA_DEVICE)
            case "$2" in
                *'|'* | *file* | *tee*) ;;
                default | sysdefault | sysdefault:* | hw:* | plughw:* | dmix:*) return 1 ;;
            esac
            echo "must be default, sysdefault[:...], hw:..., plughw:... or dmix:..."
            return 0
            ;;
    esac
    return 1
}

# Whether $1 is a plain decimal integer from $2 to $3: digits only, no sign,
# no leading zero, and short enough that the shell's arithmetic holds it.
helix_env_uint_in() {
    case "$1" in
        '' | *[!0-9]* | 0?* | ??????????*) return 1 ;;
    esac
    [ "$1" -ge "$2" ] && [ "$1" -le "$3" ]
}

# The only log files the env file may aim the app at: an absolute *.log path
# whose parent resolves to /tmp, /var/log, or a directory under those or the
# install dir that root or this user owns with no group/world write bit, with
# no dot segments, no symlink at the file itself, and - when the file exists -
# a single-link regular file owned by root or this user. Platform hooks pick
# their own firmware log directories after this file loads, so nothing else
# is needed.
# A link planted in /tmp after this check still races the app's
# open; fs.protected_symlinks closes that on the kernels we ship to.
helix_env_log_file_ok() {
    case "$1" in
        /*.log) ;;
        *) return 1 ;;
    esac
    case "$1/" in
        */../* | */./*) return 1 ;;
    esac
    [ -L "$1" ] && return 1
    # An existing file must be a regular file with no other hard link, owned
    # by root or this user: a planted hard link has the app append to an
    # arbitrary file as root where fs.protected_hardlinks=0.
    if [ -e "$1" ]; then
        [ -f "$1" ] || return 1
        _helf_nlink=$(helix_env_nlink "$1")
        case "$_helf_nlink" in
            *[!0-9]* | '') return 1 ;;
            *) [ "$_helf_nlink" -gt 1 ] && return 1 ;;
        esac
        _helf_uid=$(id -u 2>/dev/null) || _helf_uid=""
        [ -n "$_helf_uid" ] || return 1
        _helf_fst=$(helix_env_stat "$1")
        case "${_helf_fst%% *}" in
            0 | "$_helf_uid") ;;
            *) return 1 ;;
        esac
    fi
    _helf_dir=$(readlink -f "${1%/*}" 2>/dev/null) || _helf_dir=""
    _helf_inst=$(readlink -f "${INSTALL_DIR:-/nonexistent}" 2>/dev/null) || _helf_inst=""
    _helf_ok=1
    case "$_helf_dir/" in
        /tmp/ | /var/log/) _helf_ok=0 ;;
        /tmp/* | /var/log/*) _helf_ok=2 ;;
        "$_helf_inst"/*) [ -n "$_helf_inst" ] && [ -n "$_helf_dir" ] && _helf_ok=2 ;;
    esac
    # A subdirectory must be one nobody else can swap for a symlink after
    # this check: owned by root or this user, with no group/world write bit.
    if [ "$_helf_ok" = "2" ]; then
        _helf_ok=1
        _helf_st=$(helix_env_stat "$_helf_dir")
        _helf_uid=$(id -u 2>/dev/null) || _helf_uid=""
        case "${_helf_st##* }" in
            '' | *[!0-9]*) ;;
            *)
                case "${_helf_st%% *}" in
                    0 | "$_helf_uid")
                        [ -n "$_helf_uid" ] && [ "$((0${_helf_st##* } & 022))" = "0" ] && _helf_ok=0
                        ;;
                esac
                ;;
        esac
    fi
    unset _helf_dir _helf_inst _helf_st _helf_uid _helf_nlink _helf_fst
    return $_helf_ok
}

# A POSIX identifier: the one rule for names from the file and --print-env.
helix_env_is_name() {
    case "$1" in
        '' | [!A-Za-z_]* | *[!A-Za-z0-9_]*) return 1 ;;
    esac
    return 0
}

# Owner uid of REAL_DIR when it may hold the env file: REAL_DIR has no group
# or world write bit, and LINK_DIR (where the symlink lives) is owned by root
# or UID with none either. Prints 0 (root, trusted anyway) otherwise.
# Judges the two directories only, not every ancestor; walk the
# ancestors if the env file ever becomes code again.
helix_env_dir_owner() {
    _hed_link=$(helix_env_stat "$2")
    _hed_real=$(helix_env_stat "$1")
    _hed_out=0
    case "${_hed_link%% *}" in
        0 | "$3")
            case "${_hed_link##* }${_hed_real##* }" in
                '' | *[!0-9]*) ;;
                *)
                    if [ -n "$_hed_real" ] &&
                        [ "$((0${_hed_link##* } & 022))" = "0" ] &&
                        [ "$((0${_hed_real##* } & 022))" = "0" ]; then
                        _hed_out="${_hed_real%% *}"
                    fi
                    ;;
            esac
            ;;
    esac
    echo "$_hed_out"
    unset _hed_link _hed_real _hed_out
}

# "OWNER_UID DIR" when the only fault helix_env_dir_owner found with REAL_DIR
# (args as there) is a group or world write bit on REAL_DIR or LINK_DIR: the
# link sits where only root or UID could have put it, so chmod is the fix and
# chown is not. Prints nothing for any other fault.
helix_env_writable_dir() {
    _hew_link=$(helix_env_stat "$2")
    _hew_real=$(helix_env_stat "$1")
    case "${_hew_link%% *}" in
        0 | "$3") ;;
        *) unset _hew_link _hew_real; return 0 ;;
    esac
    case "${_hew_link##* }${_hew_real##* }" in
        '' | *[!0-9]*) ;;
        *)
            if [ -n "$_hew_real" ] && [ "$((0${_hew_real##* } & 022))" != "0" ]; then
                echo "${_hew_real%% *} $1"
            elif [ -n "$_hew_real" ] && [ "$((0${_hew_link##* } & 022))" != "0" ]; then
                echo "${_hew_real%% *} $2"
            fi
            ;;
    esac
    unset _hew_link _hew_real
    return 0
}

# Refuse the env file: log the detailed reason with the full fix, and hand a
# structured record to the app (prestonbrown/helixscreen#1712) so the app
# words the on-screen warning; the launcher's longer hint stays in the log.
# Callers set _hef_kind (mode|owner|chain|other), _hef_detail (the offending
# uid for owner, a short reason for other) and _hef_file (the path as
# configured). The kind decides which fields the export carries, normalized
# here so no refusal site has to clear a field: mode keeps neither middle,
# owner keeps both (detail uid + _hef_expected chown target), other and chain
# keep only the detail. kind|detail|expected|path, every field always present.
helix_env_refuse() {
    log "warning: $1 - env file skipped ($_hef_fix)"
    case "$_hef_kind" in
        owner) ;;
        mode) _hef_detail=""; _hef_expected="" ;;
        *) _hef_expected="" ;;
    esac
    export HELIX_ENV_FILE_REFUSED="$_hef_kind|$_hef_detail|$_hef_expected|$_hef_file"
    helix_env_trust_cleanup
}

# Record one skipped line for the app (prestonbrown/helixscreen#1712):
# append "label:reason" to _helix_skipped, which helix_load_env_file exports
# as HELIX_ENV_LINES_SKIPPED once the parse finishes. Labels are the variable
# name, or "line N" for a line with no parsable key; reasons are fixed
# sentences that never contain the '|' separator. Past the cap one sentinel
# entry ("more skipped") closes the list so the app can say "at least N"
# instead of naming N as the whole story; its label has a space, so no
# variable name or "line N" label can collide with it.
HELIX_ENV_SKIP_CAP=12
helix_env_note_skip() {
    if [ "$_hes_count" -ge "$HELIX_ENV_SKIP_CAP" ]; then
        if [ "$_hes_more" != 1 ]; then
            _helix_skipped="${_helix_skipped}|more skipped:not every skipped line is listed"
            _hes_more=1
        fi
        return 0
    fi
    _helix_skipped="${_helix_skipped}${_helix_skipped:+|}$1"
    _hes_count=$((_hes_count + 1))
}

helix_env_file_trusted() {
    _hef_file="$1"
    _hef_kind=other
    _hef_detail=""
    _hef_expected=""
    _hef_real=$(readlink -f "$1" 2>/dev/null) || _hef_real="$1"
    [ -n "$_hef_real" ] || _hef_real="$1"
    _hef_uid=$(id -u 2>/dev/null) || _hef_uid=""
    _hef_dir_owner=0
    _hef_wdir=""
    if [ -L "$1" ] && [ -n "$_hef_uid" ]; then
        # Only a link aimed straight at the file: a chain would let whoever
        # owns the middle link choose which file this is.
        _hef_hop=$(readlink "$1" 2>/dev/null) || _hef_hop=""
        case "$_hef_hop" in
            '') ;;
            /*) ;;
            *) _hef_hop="${1%/*}/$_hef_hop" ;;
        esac
        if [ -n "$_hef_hop" ] && [ ! -L "$_hef_hop" ]; then
            _hef_dir_owner=$(helix_env_dir_owner "${_hef_real%/*}" "${1%/*}" "$_hef_uid")
            # A directory refused only for a write bit: the file's owner is right,
            # and chowning it to root would be undone by the next web-UI save.
            if [ "$_hef_dir_owner" = "0" ]; then
                _hef_wdir=$(helix_env_writable_dir "${_hef_real%/*}" "${1%/*}" "$_hef_uid")
            fi
        fi
    fi
    if [ "$_hef_dir_owner" = "0" ]; then
        _hef_expected="root:root"
    else
        _hef_expected="$_hef_dir_owner"
    fi
    _hef_fix="fix: chown $_hef_expected $_hef_real && chmod 644 $_hef_real"
    _hef_stat=$(helix_env_stat "$1")
    if [ -z "$_hef_stat" ] || [ -z "$_hef_uid" ]; then
        _hef_detail="its owner or permissions could not be read"
        helix_env_refuse "cannot determine owner/mode of $1"
        return 1
    fi
    _hef_owner="${_hef_stat%% *}"
    _hef_mode="${_hef_stat##* }"
    if [ "$_hef_owner" != "0" ] && [ "$_hef_owner" != "$_hef_uid" ] &&
        [ "$_hef_owner" != "$_hef_dir_owner" ] && [ -n "$_hef_wdir" ] &&
        [ "${_hef_wdir%% *}" = "$_hef_owner" ]; then
        _hef_wdir="${_hef_wdir#* }"
        _hef_fix="fix: chmod g-w,o-w $_hef_wdir"
        _hef_detail="its directory $_hef_wdir is writable by other users"
        helix_env_refuse "$1 is owned by uid $_hef_owner, the owner of its directory, but $_hef_wdir is group- or world-writable"
        return 1
    fi
    if [ "$_hef_owner" != "0" ] && [ "$_hef_owner" != "$_hef_uid" ] &&
        [ "$_hef_owner" != "$_hef_dir_owner" ]; then
        _hef_kind=owner
        _hef_detail="$_hef_owner"
        helix_env_refuse "$1 is owned by uid $_hef_owner, not root, this user (uid $_hef_uid) or the owner of its directory"
        return 1
    fi
    case "$_hef_mode" in
        '' | *[!0-9]*)
            _hef_detail="its permissions could not be read"
            helix_env_refuse "unreadable mode '$_hef_mode' on $1"
            return 1
            ;;
    esac
    # 0-prefixed so the digits read as the octal stat reported them; 022 is
    # the group+world write bits. Setuid/setgid digits are unaffected by the
    # mask, so a 4755 file is judged on its 755 alone.
    if [ "$((0$_hef_mode & 022))" != "0" ]; then
        # The owner already passed the check above, so the write bits are a
        # shipping fault, not an attack: tighten the mode on the symlink's
        # target and load the file if that settles it. The re-stat stays
        # fail-closed - a chmod that reports success without taking effect
        # still refuses the file.
        if chmod 0644 "$_hef_real" 2>/dev/null; then
            _hef_again=$(helix_env_stat "$_hef_real")
            _hef_again_mode="${_hef_again##* }"
            case "$_hef_again_mode" in
                '' | *[!0-9]*) ;;
                *)
                    if [ "$((0$_hef_again_mode & 022))" = "0" ]; then
                        log "repaired $_hef_real from mode $_hef_mode to 0644 - env file loaded"
                        helix_env_trust_cleanup
                        return 0
                    fi
                    ;;
            esac
        fi
        _hef_kind=mode
        helix_env_refuse "$1 (uid $_hef_owner, mode $_hef_mode) is group- or world-writable"
        return 1
    fi
    helix_env_trust_cleanup
    return 0
}

helix_env_trust_cleanup() {
    unset _hef_stat _hef_uid _hef_owner _hef_mode _hef_real _hef_dir_owner \
        _hef_hop _hef_wdir _hef_fix _hef_again _hef_again_mode _hef_kind _hef_detail \
        _hef_expected _hef_file
}

# Literal value of a `KEY=value` line's right-hand side: one pair of matching
# surrounding quotes stripped, anything after a closing quote allowed only as
# a `# comment`, and an unquoted value cut at the first whitespace-led `#`.
# Fails (prints nothing) on an unterminated quote or text after one.
helix_env_value() {
    _hev_v="$1"
    case "$_hev_v" in
        \"*) _hev_q='"' ;;
        \'*) _hev_q="'" ;;
        *)
            _hev_v="${_hev_v%%[ 	]#*}"
            _hev_v="${_hev_v%"${_hev_v##*[! 	]}"}"
            printf '%s' "$_hev_v"
            unset _hev_v
            return 0
            ;;
    esac
    _hev_rest="${_hev_v#?}"
    _hev_ok=0
    case "$_hev_rest" in
        *"$_hev_q"*)
            _hev_after="${_hev_rest#*"$_hev_q"}"
            _hev_trim="${_hev_after#"${_hev_after%%[! 	]*}"}"
            case "$_hev_after" in
                '') _hev_ok=1 ;;
                [' 	']*)
                    case "$_hev_trim" in
                        '' | '#'*) _hev_ok=1 ;;
                    esac
                    ;;
            esac
            ;;
    esac
    [ "$_hev_ok" = "1" ] && printf '%s' "${_hev_rest%%"$_hev_q"*}"
    unset _hev_v _hev_q _hev_rest _hev_after _hev_trim
    [ "$_hev_ok" = "1" ]
    _hev_rc=$?
    unset _hev_ok
    return $_hev_rc
}

helix_load_env_file() {
    # The two handoff variables are launcher-authoritative: an ambient value
    # (systemd Environment=, an operator shell) must not fabricate a refusal
    # the launcher never made.
    unset HELIX_ENV_FILE_REFUSED HELIX_ENV_LINES_SKIPPED
    _helix_env_file=""
    for _env_path in \
        "${INSTALL_DIR}/config/helixscreen.env" \
        /etc/helixscreen/helixscreen.env; do
        if [ -f "$_env_path" ]; then
            _helix_env_file="$_env_path"
            break
        fi
    done
    unset _env_path

    [ -n "$_helix_env_file" ] || return 0

    if ! helix_env_file_trusted "$_helix_env_file"; then
        unset _helix_env_file
        return 0
    fi

    # Read each VAR=value line; only export if not already set.
    # Tolerant of common typos so users don't get a silent no-op:
    #   - CRLF line endings (env file edited on Windows)
    #   - Leading/trailing whitespace
    #   - `export VAR=value` (bash habit)
    #   - `VAR = value` (spaces around the equals sign)
    # Malformed lines emit a stderr warning instead of being dropped silently.
    _lineno=0
    _helix_file_set=""
    _helix_refused=""
    _helix_skipped=""
    _hes_count=0
    _hes_more=0
    while IFS= read -r _line || [ -n "$_line" ]; do
        _lineno=$((_lineno + 1))
        # Normalize: strip CR, trim whitespace, drop optional `export ` prefix.
        # Literal spaces+tabs in the bracket classes are deliberate (POSIX
        # `[:space:]` is unreliable in busybox sed shipped on AD5X/K1/SonicPad).
        _line=$(printf '%s' "$_line" | sed -e 's/\r$//' \
                                            -e 's/^[ 	]*//' \
                                            -e 's/[ 	]*$//' \
                                            -e 's/^export[ 	][ 	]*//')
        case "$_line" in
            '#'*|'') continue ;;
        esac
        # Require KEY=value with a valid POSIX identifier on the LHS.
        case "$_line" in
            [A-Za-z_]*=*) ;;
            *)
                log "warning: ${_helix_env_file}:${_lineno}: ignored malformed line: $_line"
                helix_env_note_skip "line ${_lineno}:malformed line"
                continue
                ;;
        esac
        _var="${_line%%=*}"
        if ! helix_env_is_name "$_var"; then
            log "warning: ${_helix_env_file}:${_lineno}: invalid variable name '$_var'"
            helix_env_note_skip "line ${_lineno}:invalid variable name"
            continue
        fi
        if ! helix_env_key_allowed "$_var"; then
            case " ${_helix_refused} " in
                *" $_var "*) ;;
                *)
                    log "warning: ${_helix_env_file}:${_lineno}: $_var is not a setting this file may change - ignored"
                    _helix_refused="${_helix_refused}${_helix_refused:+ }$_var"
                    helix_env_note_skip "${_var}:not a setting this file may change"
                    ;;
            esac
            continue
        fi
        if ! _val=$(helix_env_value "${_line#*=}"); then
            log "warning: ${_helix_env_file}:${_lineno}: unterminated quote or text after the closing quote: $_line"
            helix_env_note_skip "${_var}:unterminated quote"
            continue
        fi
        if _why=$(helix_env_value_refusal "$_var" "$_val"); then
            log "warning: ${_helix_env_file}:${_lineno}: $_var $_why; ignored"
            helix_env_note_skip "${_var}:${_why}"
            continue
        fi
        # A setting the installer or an init script reads from this file is
        # accepted and checked here but never exported: the in-app updater
        # hands its environment to install.sh, where an exported value would
        # beat the file the user has since edited. Only the families the app
        # and the launcher read themselves are exported, so a future
        # installer-side key is safe without being listed anywhere.
        case "$_var" in
            HELIX_* | MALLOC_* | MOONRAKER_*) ;;
            *) continue ;;
        esac
        # Only set if not already in environment (systemd Environment= /
        # exported parent shell vars win over the file). The eval splices in
        # only the NAME, already checked as an identifier above, never the
        # value; it reads the shell's own variable without forking a helper.
        eval "_existing=\"\${${_var}:-}\""
        if [ -z "$_existing" ]; then
            if ! export "$_var=$_val" 2>/dev/null; then
                log "warning: ${_helix_env_file}:${_lineno}: failed to export: $_line"
                helix_env_note_skip "${_var}:could not be exported"
            else
                case " ${_helix_file_set} " in
                    *" $_var "*) ;;
                    *) _helix_file_set="${_helix_file_set}${_helix_file_set:+ }$_var" ;;
                esac
            fi
        elif [ "${HELIX_DEBUG:-0}" = "1" ]; then
            # DEBUG_MODE is derived later in this script; the raw variable
            # is all that exists at parse time. The note names the winning
            # source: a duplicate key earlier in this file, or the parent
            # environment.
            case " ${_helix_file_set} " in
                *" $_var "*)
                    log "note: ${_helix_env_file}:${_lineno}: $_var already set by an earlier line of this file; this value ignored"
                    ;;
                *)
                    log "note: ${_helix_env_file}:${_lineno}: $_var already set in environment; file value ignored"
                    ;;
            esac
        fi
    done < "$_helix_env_file"
    if [ -n "$_helix_skipped" ]; then
        export HELIX_ENV_LINES_SKIPPED="$_helix_skipped"
    fi
    unset _line _var _val _why _existing _lineno _helix_file_set _helix_refused \
        _helix_skipped _hes_count _hes_more _helix_env_file
}

# Process inspection for the predecessor wait and the exit sweep below. Same
# rules as helix_klipper_co_hosted: read $HELIX_PROC_ROOT directly, never pgrep,
# and treat a process that vanishes mid-read as gone.
HELIX_NL='
'
# Binaries a launcher starts, by program name. comm is truncated to 15
# characters, so names are taken from argv instead.
HELIX_UI_PROGS="helix-watchdog helix-screen helix-screen-fbdev helix-screen-egl"

# Sets _hps_ppid and _hps_start (clock ticks after boot) from <pid>/stat.
# Fields are counted from the LAST ')' because comm may hold spaces and ')'.
helix_proc_stat() {
    _hps_ppid="" _hps_start="" _hps_line=""
    { IFS= read -r _hps_line < "$HELIX_PROC_ROOT/$1/stat"; } 2>/dev/null || return 1
    # shellcheck disable=SC2086  # field splitting is the point
    set -- ${_hps_line##*) }
    _hps_ppid=${2:-}
    _hps_start=${20:-}
    [ -n "$_hps_ppid" ]
}

# Sets _hpp_prog to the program a process runs: the basename of argv[0], or of
# argv[1] when argv[0] is a shell running a script (a shebang exec or
# `sh script`). _hpp_argv holds argv one entry per line. Both are empty for a
# process that is gone, unreadable, or plainly something else.
helix_proc_prog() {
    _hpp_prog="" _hpp_argv="" _hpp_comm=""
    # comm is a fork-free prefilter: the cmdline read below costs a process,
    # and this runs over every PID on a board with a slow CPU.
    { IFS= read -r _hpp_comm < "$HELIX_PROC_ROOT/$1/comm"; } 2>/dev/null || _hpp_comm=""
    case "$_hpp_comm" in
        ""|helix-*|sh|ash|bash|dash) ;;
        *) return 0 ;;
    esac
    _hpp_argv=$(tr '\0' '\n' 2>/dev/null < "$HELIX_PROC_ROOT/$1/cmdline") || _hpp_argv=""
    [ -n "$_hpp_argv" ] || return 0
    _hpp_prog=${_hpp_argv%%"$HELIX_NL"*}
    _hpp_prog=${_hpp_prog##*/}
    case "$_hpp_prog" in
        sh|ash|bash|dash)
            case "$_hpp_argv" in
                *"$HELIX_NL"*)
                    _hpp_prog=${_hpp_argv#*"$HELIX_NL"}
                    _hpp_prog=${_hpp_prog%%"$HELIX_NL"*}
                    _hpp_prog=${_hpp_prog##*/}
                    ;;
            esac
            ;;
    esac
    return 0
}

# Is any helix-watchdog or helix-screen process alive?
helix_ui_running() {
    for _hur_d in "$HELIX_PROC_ROOT"/[0-9]*; do
        helix_proc_prog "${_hur_d##*/}"
        case " $HELIX_UI_PROGS " in
            *" $_hpp_prog "*) return 0 ;;
        esac
    done
    return 1
}

# Is unsigned decimal $1 >= $2? 0 = yes, 1 = no, 2 = either is not a plain
# number. Compared as text, longest first, then in 9-digit chunks, so a
# value past 2^31 (a start time after ~248 days of uptime) still compares
# right in a 32-bit shell's test.
helix_uint_ge() {
    case "$1" in ''|*[!0-9]*) return 2 ;; esac
    case "$2" in ''|*[!0-9]*) return 2 ;; esac
    if [ "${#1}" -ne "${#2}" ]; then
        [ "${#1}" -gt "${#2}" ]
        return
    fi
    _hug_a=$1 _hug_b=$2
    while [ "${#_hug_a}" -gt 9 ]; do
        _hug_ra=${_hug_a#?????????} _hug_rb=${_hug_b#?????????}
        _hug_ha=${_hug_a%"$_hug_ra"} _hug_hb=${_hug_b%"$_hug_rb"}
        if [ "$_hug_ha" != "$_hug_hb" ]; then
            [ "$_hug_ha" -gt "$_hug_hb" ]
            return
        fi
        _hug_a=$_hug_ra _hug_b=$_hug_rb
    done
    [ "$_hug_a" -ge "$_hug_b" ]
}

# Sets _hlp_pids to the other launchers that started before this one. Not
# counted: this shell and its own subshells, its ancestors (a launcher that
# runs a hook which asks this question), and the --print-env and
# --wait-for-predecessor queries, which start nothing. A launcher that started
# after this one is not a predecessor, so two launchers racing each other never
# wait on each other.
helix_launcher_predecessors() {
    _hlp_pids="" _hlp_self_start="" _hlp_ancestors=" $$ "
    _hlp_pid=$PPID _hlp_hops=0
    while [ "$_hlp_pid" -gt 1 ] 2>/dev/null && [ "$_hlp_hops" -lt 64 ]; do
        _hlp_ancestors="$_hlp_ancestors$_hlp_pid "
        helix_proc_stat "$_hlp_pid" || break
        _hlp_pid=$_hps_ppid
        _hlp_hops=$((_hlp_hops + 1))
    done
    helix_proc_stat "$$" && _hlp_self_start=$_hps_start
    for _hlp_d in "$HELIX_PROC_ROOT"/[0-9]*; do
        _hlp_pid=${_hlp_d##*/}
        case "$_hlp_ancestors" in
            *" $_hlp_pid "*) continue ;;
        esac
        helix_proc_prog "$_hlp_pid"
        [ "$_hpp_prog" = "helix-launcher.sh" ] || continue
        case "$HELIX_NL$_hpp_argv$HELIX_NL" in
            *"${HELIX_NL}--print-env${HELIX_NL}"*|*"${HELIX_NL}--wait-for-predecessor${HELIX_NL}"*)
                continue ;;
        esac
        helix_proc_stat "$_hlp_pid" || continue
        [ "$_hps_ppid" != "$$" ] || continue
        # Only a start time that reads as earlier than ours counts; one that
        # cannot be compared is not evidence of a predecessor.
        if [ -n "$_hlp_self_start" ]; then
            _hlp_cmp=0
            helix_uint_ge "$_hps_start" "$_hlp_self_start" || _hlp_cmp=$?
            [ "$_hlp_cmp" -eq 1 ] || continue
        fi
        _hlp_pids="${_hlp_pids:+$_hlp_pids }$_hlp_pid"
    done
}

# Wait, bounded, for older launchers to exit. A launcher that is exiting still
# owns the instance lock through its helix-screen, and its exit trap sweeps the
# children it started, so starting on top of it races both. Always returns 0:
# after the bound the caller proceeds, and helix-watchdog's restart policy
# covers a lock that is still held.
# HELIX_LAUNCHER_PREDECESSOR_WAIT (seconds, default 10, 0 = never wait) is an
# environment override for tests and diagnosis, not a helixscreen.env key.
helix_wait_for_predecessor() {
    # $1 = "query": the UI coming back (a predecessor's respawn) also ends it.
    _hwp_query=${1:-}
    _hwp_bound=${HELIX_LAUNCHER_PREDECESSOR_WAIT:-10}
    case "$_hwp_bound" in
        ''|*[!0-9]*) _hwp_bound=10 ;;
    esac
    [ "$_hwp_bound" -gt 0 ] || return 0
    _hwp_waited=0
    helix_launcher_predecessors
    [ -n "$_hlp_pids" ] || return 0
    log "Waiting up to ${_hwp_bound}s for exiting launcher (PID ${_hlp_pids})"
    while [ -n "$_hlp_pids" ]; do
        if [ "$_hwp_waited" -ge "$_hwp_bound" ]; then
            log "Launcher (PID ${_hlp_pids}) still running after ${_hwp_waited}s; proceeding"
            return 0
        fi
        sleep 1
        _hwp_waited=$((_hwp_waited + 1))
        if [ "$_hwp_query" = "query" ] && helix_ui_running; then
            log "UI came back after ${_hwp_waited}s; launcher (PID ${_hlp_pids}) is not exiting"
            return 0
        fi
        helix_launcher_predecessors
    done
    log "Previous launcher exited after ${_hwp_waited}s"
    return 0
}

# On exit, stop what THIS launcher started and nothing else. Every child
# inherits HELIX_LAUNCHER_PID=$$ (exported before the first one starts), so a
# helix-screen or splash orphaned by a SIGKILLed watchdog still carries this
# launcher's PID, while a successor's processes carry their own launcher's. A
# sweep by name would take the successor down with us: Z-Mod restarts the UI
# by killing it by name and starting a new launcher while this one exits.
helix_stop_own_children() {
    helix_stop_children_of $$
}

# helix_stop_children_of PID: the same sweep for the processes another
# launcher started (one this launcher runs as its child, under the rollback
# guard). The launcher itself is left to its caller.
helix_stop_children_of() {
    _hso_owner=$1
    for _hso_d in "$HELIX_PROC_ROOT"/[0-9]*; do
        _hso_pid=${_hso_d##*/}
        [ "$_hso_pid" != "$$" ] || continue
        helix_proc_prog "$_hso_pid"
        case " $HELIX_UI_PROGS helix-splash " in
            *" $_hpp_prog "*) ;;
            *) continue ;;
        esac
        _hso_env=$(tr '\0' '\n' 2>/dev/null < "$_hso_d/environ") || continue
        case "$HELIX_NL$_hso_env$HELIX_NL" in
            *"${HELIX_NL}HELIX_LAUNCHER_PID=${_hso_owner}${HELIX_NL}"*)
                log "Stopping ${_hpp_prog} (PID ${_hso_pid}) started by launcher ${_hso_owner}"
                kill "$_hso_pid" 2>/dev/null || true
                ;;
        esac
    done
}

# --print-env NAME: resolve NAME exactly as the env-file read resolves it
# (shell environment first, then the file, first definition wins) and print
# the value, exiting before any other launcher work — no display side
# effects, no daemon. The init script's early-splash gate uses this so one
# parser serves every reader of helixscreen.env. NAME must be a plain
# identifier, because the lookup below splices it into an eval.
if [ "${1:-}" = "--print-env" ]; then
    if [ "$#" -ne 2 ]; then
        echo "usage: $0 --print-env NAME" >&2
        exit 2
    fi
    if ! helix_env_is_name "$2"; then
        echo "$0: --print-env: not a variable name: $2" >&2
        exit 2
    fi
    helix_load_env_file
    eval "printf '%s\n' \"\${$2:-}\""
    exit 0
fi

# --wait-for-predecessor: the platform hooks' and init script's question
# "is the launcher in the pidfile a running UI, or one on its way out?". With a
# helix-watchdog or helix-screen alive the UI is up, so answer at once; with
# neither, any older launcher is exiting, so wait for it (bounded). Z-Mod's own
# S80helixscreen reads a live launcher PID as "already running" and returns, so
# without this wait a restart lands while the old launcher exits and leaves no
# UI at all. A caller that asked exports HELIX_PREDECESSOR_WAITED=1, so the
# launcher it then starts does not wait the whole bound a second time.
if [ "${1:-}" = "--wait-for-predecessor" ]; then
    helix_ui_running || helix_wait_for_predecessor query
    exit 0
fi

# Unset either way: a value inherited by a later, unrelated start must not
# skip that start's wait.
if [ "${HELIX_PREDECESSOR_WAITED:-0}" != "1" ]; then
    helix_wait_for_predecessor
fi
unset HELIX_PREDECESSOR_WAITED

# Stop firmware display-management services that conflict with HelixScreen.
# Creality SonicPad/Nebula Pad ships display-sleep.sh which polls X11 DPMS via
# xset. When X isn't running (fbdev mode), xset fails and the script interprets
# the empty response as "monitor Off", killing the backlight every 2 seconds.
# Only a host where the unit is running is asked to stop it: is-active is a
# read, while a stop sent to a host without it still asks polkit for rights.
if command -v systemctl >/dev/null 2>&1 &&
    systemctl is-active -q display-sleep.service 2>/dev/null; then
    systemctl stop display-sleep.service 2>/dev/null || true
fi
killall display-sleep.sh 2>/dev/null || true

# Hide the Linux console text cursor (visible as a blinking block on fbdev)
# The redirect target may exist but be unwritable, and the shell reports that
# failure on whatever stderr is current when it *opens* the target — a trailing
# 2>/dev/null is applied too late to catch it. Wrap in a group so stderr is
# already silenced before the inner redirect is attempted.
{ setterm --cursor off || printf '\033[?25l' > /dev/tty1; } 2>/dev/null || true

# Parse launcher-specific arguments (POSIX-compatible, no arrays)
# Passthrough args stored as space-separated string
# CLI flags take priority over env vars; env vars are applied after env file sourcing below
PASSTHROUGH_ARGS=""
CLI_DEBUG=""
CLI_LOG_DEST=""
CLI_LOG_FILE=""
CLI_LOG_LEVEL=""
for arg in "$@"; do
    case "$arg" in
        --debug)
            CLI_DEBUG=1
            ;;
        --log-dest=*)
            CLI_LOG_DEST="${arg#--log-dest=}"
            ;;
        --log-file=*)
            CLI_LOG_FILE="${arg#--log-file=}"
            ;;
        --log-level=*)
            CLI_LOG_LEVEL="${arg#--log-level=}"
            ;;
        *)
            PASSTHROUGH_ARGS="${PASSTHROUGH_ARGS} ${arg}"
            ;;
    esac
done

# The deadline where no `timeout` exists (BusyBox on COSMOS, the CC1). This
# runs before the rollback guard, so a new binary that hangs at start would
# otherwise hold the launcher forever. A background killer ends the probe at
# the deadline; `wait` returns the moment the probe exits, so a probe that
# answers costs nothing extra. Sets _pe_out and _pe_rc (137 when the killer
# fired).
# HELIX_EGL_PROBE_SECS shortens the deadline, for tests.
probe_egl_with_deadline() {
    _pe_secs="${HELIX_EGL_PROBE_SECS:-10}"
    case "$_pe_secs" in
        '' | *[!0-9]* | 0) _pe_secs=10 ;;
    esac
    _pe_dir=$(dirname "${HELIX_LOG_FILE:-/nonexistent/x}")
    [ -d "$_pe_dir" ] && [ -w "$_pe_dir" ] || _pe_dir="${TMPDIR:-/tmp}"
    _pe_file=$(mktemp "${_pe_dir}/helix-probe-egl.XXXXXX" 2>/dev/null) || {
        _pe_out=""
        _pe_rc=1
        log "EGL probe skipped: no temporary file in ${_pe_dir}"
        return
    }
    _pe_fired="${_pe_file}.fired"
    "$1" --probe-egl >"$_pe_file" 2>&1 &
    _pe_pid=$!
    # The killer holds no descriptor of ours, so the sleep it leaves behind
    # when it is stopped keeps no caller's pipe or log open; that sleep just
    # runs out.
    (
        sleep "$_pe_secs"
        # A flag that cannot be written still ends the probe: under set -e a
        # failed redirect here would leave a hung probe running.
        : >"$_pe_fired" 2>/dev/null || :
        kill -9 "$_pe_pid" 2>/dev/null
    ) </dev/null >/dev/null 2>&1 3>&- &
    _pe_killer=$!
    _pe_rc=0
    wait "$_pe_pid" 2>/dev/null || _pe_rc=$?
    # SIGKILL, not a trapped TERM: a shell may hold a trapped signal until its
    # foreground sleep ends, which would keep this wait for the whole deadline.
    kill -9 "$_pe_killer" 2>/dev/null || true
    wait "$_pe_killer" 2>/dev/null || true
    if [ -e "$_pe_fired" ]; then
        log "EGL probe did not answer in ${_pe_secs}s; stopped it"
    fi
    _pe_out=$(cat "$_pe_file" 2>/dev/null)
    rm -f "$_pe_file" "$_pe_fired"
}

# Ask a binary whether EGL comes up on a real GPU here. Exit 0 means yes, 2
# that the binary has no display rungs to choose between, 3 that libdrm does
# not load so only fbdev can run, anything else no.
# Run as a separate process so a GPU bring-up that aborts cannot take the UI
# down with it, and under a deadline so a wedged driver cannot hold up boot.
# A binary that carries no EGL presentation path, or a system missing a GPU
# library, refuses at once, before touching the GPU.
probe_egl() {
    if command -v timeout >/dev/null 2>&1; then
        _pe_out=$(timeout 10 "$1" --probe-egl 2>&1)
        _pe_rc=$?
    else
        probe_egl_with_deadline "$1"
    fi
    if [ -n "$_pe_out" ]; then
        log "EGL probe: $_pe_out"
    fi
    return $_pe_rc
}

# True when the kernel exposes a DRM card, the only case with a rung above
# fbdev to choose. HELIX_DRI_DIR stands in for /dev/dri in tests.
has_dri_card() {
    for _hd_card in "${HELIX_DRI_DIR:-/dev/dri}"/card*; do
        if [ -e "$_hd_card" ]; then
            return 0
        fi
    done
    return 1
}

# The display backend to hand helix-screen; prints nothing when the app should
# auto-detect. Three rungs: `egl` presents through EGL/OpenGL ES, `drm` through
# DRM dumb buffers, `fbdev` into /dev/fb0. The app falls back to fbdev itself
# when DRM or its libraries are missing, so only the top two are probed for.
#
# The EGL rung is taken only when the probe reports a hardware renderer.
# Succeeding into a software rasterizer such as llvmpipe is worse than failing,
# because it spends CPU to save CPU. A binary built without rungs (AD5M, K1,
# U1 and the other single-backend platforms) answers 2 and auto-detects.
app_display_backend() {
    if [ -n "${HELIX_DISPLAY_BACKEND:-}" ]; then
        echo "$HELIX_DISPLAY_BACKEND"
        return
    fi
    has_dri_card || return 0
    # Written so a refusal is a value, not a failure `set -e` would act on.
    _ab_rc=0
    probe_egl "$1" || _ab_rc=$?
    case $_ab_rc in
        0)
            echo egl
            ;;
        2) ;;
        3)
            echo fbdev
            ;;
        *)
            log "EGL unavailable here — using DRM dumb buffers"
            echo drm
            ;;
    esac
}

# Unbind the kernel console (fbcon) for a framebuffer UI, which it would paint
# kernel text over. vtcon1 is fbcon; vtcon0 is the dummy. A DRM backend (drm,
# egl) keeps fbcon bound: it sets KD_GRAPHICS on its VT, which stops the text,
# and Ctrl+Alt+Fn needs fbcon to draw the console it switches to (#955).
# Writing the bind file needs root; as the service user this does nothing, and
# the unit's own ExecStartPre has already decided. HELIX_VTCONSOLE_DIR stands
# in for /sys/class/vtconsole in tests.
release_fbcon_for_backend() {
    case "${1:-}" in
        drm | egl) return 0 ;;
    esac
    for vtcon in "${HELIX_VTCONSOLE_DIR:-/sys/class/vtconsole}"/vtcon*/bind; do
        { [ -f "$vtcon" ] && echo 0 > "$vtcon"; } 2>/dev/null || true
    done
}

SPLASH_BIN="${BIN_DIR}/helix-splash"
WATCHDOG_BIN="${BIN_DIR}/helix-watchdog"

# Point OpenSSL (the app's own, libhv's default context, child processes) at a CA
# bundle. The shipped bundle comes first, matching find_ca_store() in
# src/network/tls_trust.cpp: stock printer stores are years old and the bundle is
# refreshed every release. Static glibc builds embed compiled-in cert paths from
# the Docker build container, which don't exist on the device. A user-set
# SSL_CERT_FILE wins.
if [ -z "${SSL_CERT_FILE:-}" ]; then
    if [ -s "${INSTALL_DIR}/certs/ca-certificates.crt" ]; then
        export SSL_CERT_FILE="${INSTALL_DIR}/certs/ca-certificates.crt"
    else
        for _cert_path in \
            /etc/ssl/certs/ca-certificates.crt \
            /etc/pki/tls/certs/ca-bundle.crt \
            /etc/ssl/cert.pem; do
            if [ -f "$_cert_path" ]; then
                export SSL_CERT_FILE="$_cert_path"
                break
            fi
        done
        unset _cert_path
    fi
fi

# Z-Mod's own S80helixscreen never runs restore-user-config.sh, and its
# Moonraker update rmtree()s the install root, config/ included. Relink the
# user files from the state root before anything reads helixscreen.env or the
# platform hooks. The script acts only on that layout (#2085).
if [ -f "${INSTALL_DIR}/config/restore-user-config.sh" ]; then
    HELIX_RESTORE_ZMOD_ONLY=1 IDIR="$INSTALL_DIR" \
        sh "${INSTALL_DIR}/config/restore-user-config.sh" 2>/dev/null || true
fi

helix_load_env_file

# Heap-corruption diagnostics on constrained embedded glibc platforms where
# ASAN is not feasible and crash reports otherwise show only libc frames.
# MALLOC_CHECK_=3 aborts on malloc metadata corruption and prints a glibc
# diagnostic line to stderr/syslog BEFORE the SIGABRT — pinpoints the
# corruption class (double free, invalid pointer, corrupted size) that would
# otherwise be invisible. MALLOC_PERTURB_=165 poisons freed memory so
# use-after-free surfaces at the actual read, not six allocations later.
# Applied ONLY on AD5M/AD5X (Flashforge ZMOD/Forge-X/KlipperMod) where we
# have no test hardware and AD5X crash bundles have been unactionable.
# Set MALLOC_CHECK_=0 in helixscreen.env to disable.
_arch=$(uname -m)
_kernel=$(uname -r)
_enable_heap_diag=0

# AD5M / AD5M Pro (armv7l, Flashforge firmware — kernel 5.4.61).
# Exclude CC1 (OpenCentauri COSMOS) and K2 (Tina Linux) which share armv7l.
if [ "$_arch" = "armv7l" ] && echo "$_kernel" | grep -q "ad5m\|5.4.61"; then
    if [ ! -x /usr/bin/update-cosmos ] && [ ! -d /mnt/UDISK ]; then
        _enable_heap_diag=1
    fi
fi

# AD5X (MIPS — ZMOD or Forge-X mod tree on FlashForge AD5X, Ingenic X2600).
# ZMOD hosts carry the /ZMOD marker or FlashForge's own /usr/prog dir; a
# Forge-X chroot has neither — and no /usr/data either, since the chroot binds
# /usr/data at /opt — but the mod's git tree stays reachable and
# its descriptor in it is the evidence (.shell/platform.sh on the AD5X fork,
# .shell/common.sh upstream). K1 shares mips and carries none of the markers,
# so the arch alone never arms this. Same rule as helix::flashforge_mod_tree()
# (its Forge-X half is helix::forgex_mod_tree_present(), which install_provenance
# also calls) and scripts/lib/installer/host_profile.sh's HOST_MOD_ROOT probe. Probes resolve under
# HELIX_AD5X_PROBE_ROOT (default /) so the bats suite can point the predicate
# at a sandbox root instead of touching the real filesystem.
_ad5x_root="${HELIX_AD5X_PROBE_ROOT:-/}"
_ad5x_root="${_ad5x_root%/}"
if [ "$_arch" = "mips" ] && {
     [ -f "${_ad5x_root}/ZMOD" ] ||
     [ -d "${_ad5x_root}/usr/prog" ] ||
     [ -f "${_ad5x_root}/opt/config/mod/.shell/platform.sh" ] ||
     [ -f "${_ad5x_root}/opt/config/mod/.shell/common.sh" ] ||
     [ -f "${_ad5x_root}/usr/data/config/mod/.shell/platform.sh" ] ||
     [ -f "${_ad5x_root}/usr/data/config/mod/.shell/common.sh" ]
   }; then
    _enable_heap_diag=1
fi
unset _ad5x_root

if [ "$_enable_heap_diag" = "1" ]; then
    [ -z "${MALLOC_CHECK_:-}" ] && export MALLOC_CHECK_=3
    [ -z "${MALLOC_PERTURB_:-}" ] && export MALLOC_PERTURB_=165
fi
unset _arch _kernel _enable_heap_diag

# Cap glibc's per-thread malloc arenas on memory-constrained boards.
#
# glibc spawns up to 8*ncores secondary arenas on demand. Each reserves
# HEAP_MAX_SIZE (1 MB on 32-bit ARM) of address space and commits a head.
# helix-screen runs ~12 threads, and they are IO-bound (websocket, HTTP,
# thumbnail workers), not allocation-bound, so the extra arenas buy no
# measurable contention relief and cost real memory.
#
# Measured on a CC1 (114 MB RAM), fresh processes at the same age:
#   default             18,360 kB RSS / 7,352 kB anon / 4 secondary arenas
#   MALLOC_ARENA_MAX=2  17,060 kB RSS / 6,180 kB anon / 1 secondary arena
#   MALLOC_ARENA_MAX=1  anon+swap 6,016 kB against 6,385 kB at 2 (two runs
#                       each, idle and after a panel walk); the one secondary
#                       arena left at 2 measured 0.1-1.5 MB
#
# Anonymous is the expensive kind on these boards: file pages can be dropped,
# anonymous pages can only be swapped. helix-screen's working set already keeps
# these devices in continuous reclaim, and the pages the kernel steals belong to
# Klipper and Moonraker (measured on a CC1: 3675 and 5526 major faults against
# helix-screen's 68). A Klipper stalled on flash IO is a "Timer too close".
#
# Two tiers, gated on total RAM rather than a platform list, because a list is
# the thing that has to be remembered for every new board and silently isn't:
# under 256 MB (AD5M 110 MB, CC1 112 MB, K1C 209 MB) one arena, under 512 MB
# (K2 Plus 488 MB) two, and above that glibc's default. Measured fleet: AD5M
# 110 MB, CC1 112 MB, K1C 209 MB, K2 Plus 488 MB, Snapmaker U1 962 MB, CB1
# 987 MB; both lines sit inside a 2x gap, not on an edge.
# A value already set (helixscreen.env or the environment) always wins.
: "${HELIX_MEMINFO_FILE:=/proc/meminfo}"
HELIX_CONSTRAINED_MEM_KB=${HELIX_CONSTRAINED_MEM_KB:-524288}
if [ -z "${MALLOC_ARENA_MAX:-}" ]; then
    _mem_total_kb=$(helix_mem_total_kb)
    if [ -n "$_mem_total_kb" ] && [ "$_mem_total_kb" -lt 262144 ]; then
        export MALLOC_ARENA_MAX=1
    elif [ -n "$_mem_total_kb" ] && [ "$_mem_total_kb" -lt "$HELIX_CONSTRAINED_MEM_KB" ]; then
        export MALLOC_ARENA_MAX=2
    fi
    unset _mem_total_kb
fi

MAIN_BIN="${BIN_DIR}/helix-screen"

# Decided AFTER the env file is sourced, so HELIX_DISPLAY_BACKEND there wins
_app_backend=$(app_display_backend "${MAIN_BIN}")
if [ -n "$_app_backend" ]; then
    export HELIX_DISPLAY_BACKEND="$_app_backend"
else
    unset HELIX_DISPLAY_BACKEND
fi
unset _app_backend
release_fbcon_for_backend "${HELIX_DISPLAY_BACKEND:-}"

# Verify main binary exists
if [ ! -x "${MAIN_BIN}" ]; then
    echo "Error: Cannot find helix-screen binary at ${MAIN_BIN}" >&2
    exit 1
fi
log "Selected binary: $(basename "${MAIN_BIN}")"

# Resolve a writable path for the boot-splash heartbeat file and export it so
# the splash binary (via the watchdog), platform hooks, and helix-screen all
# resolve the SAME path. The default /tmp is READ-ONLY inside the service mount
# namespace on ProtectSystem=strict installs (Creality Sonic Pad, OrangePi
# Zero3), where the heartbeat write below silently fails and the splash can
# blank on a slow boot. Prefer /tmp so behavior and any external readers are
# unchanged on normal devices; fall back to the (writable) install dir
# otherwise. A user override from helixscreen.env is respected (already set).
if [ -z "${HELIX_SPLASH_STATUS_FILE:-}" ]; then
    for _sp_dir in /tmp /var/tmp "${INSTALL_DIR}"; do
        if ( : > "${_sp_dir}/.helix-splash-probe.$$" ) 2>/dev/null; then
            rm -f "${_sp_dir}/.helix-splash-probe.$$" 2>/dev/null || true
            HELIX_SPLASH_STATUS_FILE="${_sp_dir}/helix-splash-status"
            export HELIX_SPLASH_STATUS_FILE
            log "Splash status file: ${HELIX_SPLASH_STATUS_FILE}"
            break
        fi
    done
    unset _sp_dir
fi

# Source platform hooks if present and run platform_pre_start. The init
# script (S90helixscreen) also runs this on production boot — as a subshell,
# for side effects only — but dev deploys (`make deploy-*` → restart
# launcher directly) bypass init.d, so the launcher needs to fire it too —
# otherwise platform-specific setup like stopping the stock UI or loading
# the WiFi driver never happens during iterative testing. Calls are
# idempotent (active flag is just a touch, load functions check before
# acting), so production boot stays correct.
#
# Firing the hook HERE is what holds the precedence rule: the env file above
# and the parent shell's own variables are already in place, so a hook's
# guarded default fills only what nothing else set —
#   shell environment > helixscreen.env > platform hook > built-in.
# That rule governs this launcher's environment. A caller that must resolve
# one of these variables before exec'ing this script (the init script's
# early-splash HELIX_NO_SPLASH gate) asks this launcher via
# `helix-launcher.sh --print-env NAME` — helix_load_env_file above answers
# the query — so every reader of helixscreen.env shares one parser and one
# resolution order. Any caller that runs platform_pre_start before exec'ing
# this script must confine its exports the way the init script does, or its
# hook defaults arrive as "already set" and outrank the operator's env file.
PLATFORM_HOOKS="${INSTALL_DIR}/platform/hooks.sh"
if [ -f "${PLATFORM_HOOKS}" ]; then
    # shellcheck disable=SC1090  # path depends on INSTALL_DIR
    . "${PLATFORM_HOOKS}"
    if command -v platform_pre_start >/dev/null 2>&1; then
        platform_pre_start || true
    fi
fi

# Resolve debug/logging settings: CLI flags > env vars (incl. env file) > defaults.
#
# MUST come after the platform-hooks block above. The platform hooks export
# HELIX_LOG_DEST / HELIX_LOG_FILE from platform_pre_start (every AD5M, AD5X,
# K1/K2 and CC1 hook; the Pi, QIDI, M1 and Snapmaker U1 targets have no
# firmware log archiver to feed) to steer the app log onto a partition that
# is persistent AND captured by that firmware's log archiver.
# Resolved any earlier, those variables are unset: --log-dest/--log-file never
# reach the binary and the app log falls back to auto-detection (syslog on
# Linux). That binds every launch path the same way: the init script runs
# platform_pre_start in a subshell for side effects only, so the exports
# these lines see come from the hook call above, whether we were started by
# init, a `make deploy-*` restart, or by hand.
DEBUG_MODE="${CLI_DEBUG:-${HELIX_DEBUG:-0}}"
LOG_DEST="${CLI_LOG_DEST:-${HELIX_LOG_DEST:-auto}}"
LOG_FILE="${CLI_LOG_FILE:-${HELIX_LOG_FILE:-}}"
LOG_LEVEL="${CLI_LOG_LEVEL:-${HELIX_LOG_LEVEL:-}}"

# Check if watchdog is available (embedded targets only, provides crash recovery)
USE_WATCHDOG=0
if [ -x "${WATCHDOG_BIN}" ]; then
    USE_WATCHDOG=1
    log "Watchdog available: crash recovery enabled"
fi

# Automatic-update rollback (#1304). The guard needs the watchdog: an update
# restart under it hands control back to this loop. The app learns from
# HELIX_ROLLBACK_DIR that a guard is listening, and keeps its marker files
# there, beside the install rather than inside it so a swap leaves them alone.
if [ "${USE_WATCHDOG}" = "1" ]; then
    # One directory per install, so two installs beside each other never read
    # each other's markers.
    : "${HELIX_ROLLBACK_DIR:=$(dirname "${INSTALL_DIR}")/.helixscreen/rollback-$(basename "${INSTALL_DIR}")}"
    if mkdir -p "${HELIX_ROLLBACK_DIR}" 2>/dev/null && [ -w "${HELIX_ROLLBACK_DIR}" ]; then
        export HELIX_ROLLBACK_DIR
    else
        log "Rollback guard off: ${HELIX_ROLLBACK_DIR} is not writable"
        unset HELIX_ROLLBACK_DIR
    fi
else
    unset HELIX_ROLLBACK_DIR
fi

# Check if splash is already running (started by init script for earlier visibility)
# If so, pass the PID to helix-screen for cleanup, and don't start another
# HELIX_NO_SPLASH=1 disables splash entirely (for debugging)
SPLASH_ARGS=""
if [ "${HELIX_NO_SPLASH:-0}" = "1" ]; then
    log "Splash disabled (HELIX_NO_SPLASH=1)"
elif [ -n "${HELIX_SPLASH_PID}" ]; then
    # Splash was pre-started by init script, pass PID to watchdog (before --)
    # so watchdog can forward it to helix-screen on first launch
    SPLASH_ARGS="--splash-pid=${HELIX_SPLASH_PID}"
    log "Using pre-started splash (PID ${HELIX_SPLASH_PID})"
elif [ -x "${SPLASH_BIN}" ]; then
    # No pre-started splash, let watchdog manage it
    SPLASH_ARGS="--splash-bin=${SPLASH_BIN}"
    log "Splash binary: ${SPLASH_BIN}"
fi

# Set when we are intentionally tearing down (a caught signal or normal exit),
# so the boot-time respawn loop below never fights a deliberate `init stop`.
HELIX_SHUTTING_DOWN=0

# Cleanup function for signal handling
cleanup() {
    HELIX_SHUTTING_DOWN=1
    log "Shutting down..."
    # A trap runs only after the foreground child returns, so what is left is
    # an orphan of a SIGKILLed watchdog. Never sweep by name: that is the
    # init script's stop(), and here it would also kill a successor.
    helix_stop_own_children
    # A launch running under the rollback guard is a child launcher with its
    # own processes.
    if [ -n "${RB_CHILD_PID:-}" ]; then
        helix_rollback_stop_child "${RB_CHILD_PID}"
    fi
    # Remove the GUI pidfile we advertised (CC1 gui-switcher) so a stale PID
    # can't be signalled after we exit, unless a successor's live watchdog has
    # already rewritten it. HELIX_GUI_PIDFILE is exported by the platform hook;
    # unset elsewhere this is a harmless no-op.
    if [ -n "${HELIX_GUI_PIDFILE:-}" ] && [ -f "${HELIX_GUI_PIDFILE}" ]; then
        _gui_pid=$(cat "${HELIX_GUI_PIDFILE}" 2>/dev/null || true)
        if [ -z "${_gui_pid}" ] || ! kill -0 "${_gui_pid}" 2>/dev/null; then
            rm -f "${HELIX_GUI_PIDFILE}" 2>/dev/null || true
        fi
    fi
}

# Marks every process this launcher starts (see helix_stop_own_children).
export HELIX_LAUNCHER_PID=$$
trap cleanup EXIT INT TERM

log "Starting main application"

# Build command flags
EXTRA_FLAGS=""

# Log level: named level takes priority over HELIX_DEBUG
if [ -n "${LOG_LEVEL}" ]; then
    EXTRA_FLAGS="--log-level=${LOG_LEVEL}"
    log "Log level: ${LOG_LEVEL}"
elif [ "${DEBUG_MODE}" = "1" ]; then
    EXTRA_FLAGS="-vv"
    log "Debug mode enabled (debug-level logging)"
fi

# Logging destination
if [ "${LOG_DEST}" != "auto" ]; then
    EXTRA_FLAGS="${EXTRA_FLAGS} --log-dest=${LOG_DEST}"
    log "Log destination: ${LOG_DEST}"
fi

# Explicit log file path (only meaningful with --log-dest=file)
if [ -n "${LOG_FILE}" ]; then
    EXTRA_FLAGS="${EXTRA_FLAGS} --log-file=${LOG_FILE}"
    log "Log file: ${LOG_FILE}"
fi

# DPI override (env var only — CLI passthrough handles --dpi directly)
if [ -n "${HELIX_DPI:-}" ]; then
    EXTRA_FLAGS="${EXTRA_FLAGS} --dpi ${HELIX_DPI}"
    log "DPI override: ${HELIX_DPI}"
fi

# Skip internal splash screen
if [ "${HELIX_SKIP_SPLASH:-0}" = "1" ]; then
    EXTRA_FLAGS="${EXTRA_FLAGS} --skip-splash"
    log "Splash screen disabled (HELIX_SKIP_SPLASH=1)"
fi

# Remote control server (helix-screen ctl). The server only listens when the app
# is started with --remote or --test, and the SysV/systemd units exec this
# launcher with no arguments — so without an env var there is no way to reach a
# deployed device with `ctl` at all, and diagnosing a display problem means
# physically walking to the printer. Off by default: it opens a control socket
# that can drive the entire UI.
if [ "${HELIX_REMOTE_CONTROL:-0}" = "1" ]; then
    EXTRA_FLAGS="${EXTRA_FLAGS} --remote"
    # "requested", not "enabled": the bind happens later, inside the app, and
    # can still fail. Whether it listens is the app's [RemoteControl] line.
    log "Remote control requested (HELIX_REMOTE_CONTROL=1)"
    if [ -n "${HELIX_REMOTE_SOCKET:-}" ]; then
        EXTRA_FLAGS="${EXTRA_FLAGS} --remote-socket ${HELIX_REMOTE_SOCKET}"
        log "Remote control socket: ${HELIX_REMOTE_SOCKET}"
    fi
fi

# Run UI at reduced priority (nice +10) when co-hosted with Klipper/Moonraker
# so the printer control loop keeps CPU headroom for stepper timing and MCU
# comms. Skipped on standalone displays (remote SonicPad, dev workstation,
# kiosk pointed at a network printer). Done HERE — after platform hooks and
# the SysV init's platform_wait_for_services — so Klipper has had time to
# come up before we probe for it. Children inherit the nice value, so the
# watchdog, helix-screen, and splash all run at +10. Raising nice is
# unprivileged, so this works as the non-root service user.
# Override with HELIX_NICE=<n> in helixscreen.env (HELIX_NICE=0 disables).
if helix_klipper_co_hosted; then
    _helix_nice="${HELIX_NICE:-10}"
    if [ "${_helix_nice}" != "0" ]; then
        if renice "${_helix_nice}" $$ >/dev/null 2>&1; then
            log "Co-hosted with Klipper/Moonraker — running at nice +${_helix_nice}"
        fi
    fi
    unset _helix_nice

    # On a small board, volunteer helix-screen as the kernel's first OOM
    # victim. Co-hosted means Klipper is on this board, and Klipper cannot be
    # restarted mid-print without ruining the job, while helix-screen has
    # helix-watchdog sitting behind it. Measured on an AD5M (110MB total): every process sat at
    # oom_score_adj 0, leaving the kill order Moonraker (score 156), Klipper
    # (92), helix-screen (69) — exactly backwards.
    #
    # Exported rather than applied here, because oom_score_adj is inherited
    # across fork and preserved across exec: setting it on the launcher would
    # mark this shell and helix-watchdog too, and killing the watchdog is what
    # stops helix-screen from coming back. helix-screen applies it to
    # /proc/self instead, so only the process actually holding the memory
    # volunteers. Raising the value is unprivileged, so this works as the
    # non-root service user; only lowering below 0 needs CAP_SYS_RESOURCE.
    #
    # The default follows total RAM (helix_default_oom_score_adj).
    # Override with HELIX_OOM_SCORE_ADJ=<n> in helixscreen.env (0 disables).
    _helix_mem_kb=$(helix_mem_total_kb)
    _helix_oom="${HELIX_OOM_SCORE_ADJ:-$(helix_default_oom_score_adj "$_helix_mem_kb")}"
    _helix_mem_note="MemTotal ${_helix_mem_kb:-unknown} kB"
    if [ "${_helix_oom}" != "0" ]; then
        export HELIX_OOM_SCORE_ADJ="${_helix_oom}"
        log "Co-hosted with Klipper/Moonraker — helix-screen oom_score_adj +${_helix_oom} (${_helix_mem_note})"
    else
        log "Co-hosted with Klipper/Moonraker — helix-screen oom_score_adj 0 (${_helix_mem_note})"
    fi
    unset _helix_oom _helix_mem_kb _helix_mem_note
fi

# Runtime crash fallback predicate. Defined before the run loop so it is
# available on every iteration.
# Only retry on genuine crashes, NOT on signal-based exits (SIGTERM from systemctl stop,
# SIGKILL, SIGINT, SIGHUP). A crash signal is named rather than numbered: signal
# numbers differ by architecture (SIGBUS is 7 on ARM and x86, 10 on MIPS).
#
# 42 is helix-watchdog's kRestartLoopExitCode: the supervisor already retried
# and concluded the failure will not resolve itself. Re-running the whole
# watchdog against the fbdev binary just reproduces it, so it is excluded even
# though it falls inside the 1..127 "worth retrying" range.
WATCHDOG_GIVE_UP_EXIT_CODE=42

_is_crash_exit() {
    if [ "$1" = "$WATCHDOG_GIVE_UP_EXIT_CODE" ]; then
        return 1
    fi
    if [ "$1" -gt 128 ] 2>/dev/null; then
        _crash_sig=$(kill -l "$(($1 - 128))" 2>/dev/null)
        case "${_crash_sig#SIG}" in
            ILL|TRAP|ABRT|IOT|BUS|FPE|SEGV|SYS) return 0 ;;
        esac
        return 1
    fi
    # Non-signal exits (1-127) are also worth retrying (e.g., GL init failure)
    [ "$1" -gt 0 ] && [ "$1" -lt 128 ]
}

# --- Automatic-update rollback guard (#1304) ---------------------------------
# After an automatic install the app leaves update_rollback.armed in
# HELIX_ROLLBACK_DIR, naming the kept previous tree, and the watchdog hands
# the update restart back to this loop. The guarded launch runs the NEW
# tree's own launcher as a child of this one, so its script, platform hooks
# and environment are on trial together with its binaries. A background
# watcher waits for the new version to report itself healthy (.healthy) or
# to ask for a rollback (.request, the app's crash-loop detector), and gives
# up after the window. Anything but a healthy report or a stop (.stopping,
# written by the watchdog, or a signal to this launcher) puts the previous
# tree back and starts it, leaving .result for the restored app. Every guarded
# start counts toward HELIX_ROLLBACK_MAX_STARTS before it runs, so a power
# loss, a reset or a reboot loop runs out; a recorded stop gives its start
# back, up to HELIX_ROLLBACK_MAX_STOPS times (.stops), after which stops
# count too, so a loop of stops runs out as well. Under helixscreen.service a
# healthy report first ends the launch so the service restarts with the new
# units, and the previous tree is kept until that start is healthy too
# (.phase = units).
HELIX_ROLLBACK_WINDOW="${HELIX_ROLLBACK_WINDOW:-600}"
HELIX_ROLLBACK_POLL="${HELIX_ROLLBACK_POLL:-5}"
HELIX_ROLLBACK_MAX_STARTS="${HELIX_ROLLBACK_MAX_STARTS:-3}"
HELIX_ROLLBACK_MAX_STOPS="${HELIX_ROLLBACK_MAX_STOPS:-10}"
# A garbled cap would make every comparison against it false: no limit at all.
case "${HELIX_ROLLBACK_MAX_STARTS}" in '' | *[!0-9]*) HELIX_ROLLBACK_MAX_STARTS=3 ;; esac
case "${HELIX_ROLLBACK_MAX_STOPS}" in '' | *[!0-9]*) HELIX_ROLLBACK_MAX_STOPS=10 ;; esac

helix_rollback_file() {
    printf '%s/update_rollback.%s' "${HELIX_ROLLBACK_DIR}" "$1"
}

# helix_rollback_value FILE KEY: the first KEY=value line's value.
helix_rollback_value() {
    sed -n "s/^$2=//p" "$1" 2>/dev/null | head -n 1
}

# A marker exists, valid or not. The watchdog hands the update restart back
# on exactly this, so this loop must always relaunch when it sees one.
helix_rollback_marker_present() {
    [ -n "${HELIX_ROLLBACK_DIR:-}" ] && [ -f "$(helix_rollback_file armed)" ]
}

# The armed marker goes last: its absence tells the app the guard is over and
# a new install may arm, so no trial file may outlive it, and nothing may
# remove a marker that a new install writes once it is gone.
helix_rollback_disarm() {
    for _hrd_f in starts stops healthy request stopping busy phase handoff guard armed; do
        rm -f "$(helix_rollback_file "$_hrd_f")" 2>/dev/null || true
    done
}

# helix_rollback_real DIR: DIR with every symlink resolved, or nothing.
helix_rollback_real() {
    (cd "$1" 2>/dev/null && pwd -P)
}

# Is $1 (resolved) the sibling ${RB_INSTALL_REAL}.old[.N] holding a binary?
helix_rollback_is_kept_copy() {
    case "$1" in
        "${RB_INSTALL_REAL}.old") ;;
        "${RB_INSTALL_REAL}.old."*)
            case "${1#"${RB_INSTALL_REAL}.old."}" in
                "" | *[!0-9]*) return 1 ;;
            esac
            ;;
        *) return 1 ;;
    esac
    [ -x "$1/bin/helix-screen" ]
}

# Is a usable rollback armed for THIS install? Sets RB_PREVIOUS (resolved),
# RB_INSTALL_REAL, RB_FROM and RB_TO. Paths are compared resolved: the app
# names its install by /proc/self/exe, while this launcher may run through a
# symlink. A marker naming another tree is dropped, and a kept copy it named
# is removed when it is this install's own sibling, since nothing will
# restore it.
helix_rollback_armed() {
    helix_rollback_marker_present || return 1
    _hra_m=$(helix_rollback_file armed)
    RB_INSTALL_REAL=$(helix_rollback_real "${INSTALL_DIR}")
    RB_PREVIOUS=$(helix_rollback_real "$(helix_rollback_value "$_hra_m" previous_dir)")
    RB_FROM=$(helix_rollback_value "$_hra_m" from_version)
    RB_TO=$(helix_rollback_value "$_hra_m" to_version)
    _hra_install=$(helix_rollback_value "$_hra_m" install_dir)
    _hra_ok=1
    [ -n "${RB_INSTALL_REAL}" ] || _hra_ok=0
    [ "$(helix_rollback_real "$_hra_install")" = "${RB_INSTALL_REAL}" ] || _hra_ok=0
    if [ "$_hra_ok" = "1" ] && helix_rollback_is_kept_copy "${RB_PREVIOUS}"; then
        return 0
    fi
    log "Rollback marker unusable (install ${_hra_install}, previous ${RB_PREVIOUS:-none}); dropping it"
    if [ -n "${RB_INSTALL_REAL}" ] && [ -n "${RB_PREVIOUS}" ] && helix_rollback_is_kept_copy "${RB_PREVIOUS}"; then
        log "Removing the kept copy nothing will restore: ${RB_PREVIOUS}"
        rm -rf "${RB_PREVIOUS}" 2>/dev/null || true
    fi
    helix_rollback_disarm
    return 1
}

# helix_rollback_count NAME: the counter file's value, 0 when absent or garbled.
helix_rollback_count() {
    _hrc_v=$(cat "$(helix_rollback_file "$1")" 2>/dev/null || echo 0)
    case "$_hrc_v" in "" | *[!0-9]*) _hrc_v=0 ;; esac
    echo "$_hrc_v"
}

# helix_rollback_set_count NAME VALUE: replace the counter file whole. A power
# loss mid-write leaves the old value, never an empty file that reads as 0.
helix_rollback_set_count() {
    _hsc_f=$(helix_rollback_file "$1")
    { echo "$2" > "${_hsc_f}.tmp" && mv "${_hsc_f}.tmp" "${_hsc_f}"; } 2>/dev/null
}

# A guarded launch ended by a recorded stop gives back the start it spent,
# while the stop budget lasts. The stop is recorded before the start is
# returned: a power loss between the two writes spends both, and a start is
# never refunded without its stop on record.
helix_rollback_refund_start() {
    [ ! -f "$(helix_rollback_file request)" ] || return 0
    _hrf_stops=$(helix_rollback_count stops)
    if [ "$_hrf_stops" -ge "${HELIX_ROLLBACK_MAX_STOPS}" ]; then
        log "Stop ${_hrf_stops} of the rollback window exceeds HELIX_ROLLBACK_MAX_STOPS; it counts as a start"
        return 0
    fi
    helix_rollback_set_count stops $((_hrf_stops + 1)) || return 0
    _hrf_starts=$(helix_rollback_count starts)
    [ "$_hrf_starts" -gt 0 ] || return 0
    helix_rollback_set_count starts $((_hrf_starts - 1)) || true
}

# The new version passed: the previous tree is no longer needed.
helix_rollback_finish_healthy() {
    log "v${RB_TO} is healthy; removing the kept v${RB_FROM} at ${RB_PREVIOUS}"
    rm -rf "${RB_PREVIOUS}" 2>/dev/null || true
    helix_rollback_disarm
}

# helix_rollback_restore REASON: put the previous tree back. 0 when it is in
# place (the caller then starts it). 1 when the swap failed (the new tree
# stays, the marker is dropped so it is not retried every start), or when a
# stop is underway: before the swap nothing moves and the marker stays; during
# it the swap completes, .result is written and the marker dropped, and the
# restored version starts on the next start instead of during the stop.
helix_rollback_restore() {
    [ "${HELIX_SHUTTING_DOWN:-0}" != "1" ] || return 1
    _hrr_failed="${RB_INSTALL_REAL}.failed"
    log "Rolling back v${RB_TO} to v${RB_FROM} (reason: $1)"
    # The renames below change release_info.json, which helixscreen-update.path
    # watches; this sentinel tells it the restart is handled here.
    touch "$(dirname "${INSTALL_DIR}")/.helixscreen/self_restart_sentinel" 2>/dev/null || true
    rm -rf "${_hrr_failed}" 2>/dev/null || true
    if ! mv "${RB_INSTALL_REAL}" "${_hrr_failed}" 2>/dev/null; then
        log "Rollback failed: could not move ${RB_INSTALL_REAL} aside; keeping v${RB_TO}"
        helix_rollback_disarm
        return 1
    fi
    if ! mv "${RB_PREVIOUS}" "${RB_INSTALL_REAL}" 2>/dev/null; then
        mv "${_hrr_failed}" "${RB_INSTALL_REAL}" 2>/dev/null || true
        log "Rollback failed: could not move ${RB_PREVIOUS} into place; keeping v${RB_TO}"
        helix_rollback_disarm
        return 1
    fi
    rm -rf "${_hrr_failed}" 2>/dev/null || true
    helix_rollback_clear_trial_markers
    _hrr_result=$(helix_rollback_file result)
    { printf 'from_version=%s\nto_version=%s\nreason=%s\n' "${RB_FROM}" "${RB_TO}" "$1" \
        > "${_hrr_result}.tmp" && mv "${_hrr_result}.tmp" "${_hrr_result}"; } 2>/dev/null || true
    helix_rollback_disarm
    log "Rolled back to v${RB_FROM}"
    # A stop that arrived during the swap: the restored version starts on the
    # next start instead of during the stop.
    [ "${HELIX_SHUTTING_DOWN:-0}" != "1" ] || return 1
    return 0
}

# The failed version's crash state must not carry over to the restored one: the
# watchdog's Safe Mode marker would start it without its printer connection,
# and the crash-restart timestamps would count toward its own crash loop.
# These live in the app's config dir (HELIX_CONFIG_DIR, else config/ under the
# install) and, for the Safe Mode marker, a /tmp fallback.
helix_rollback_clear_trial_markers() {
    for _hct_dir in "${HELIX_CONFIG_DIR:-}" "${INSTALL_DIR}/config"; do
        [ -n "$_hct_dir" ] || continue
        for _hct_f in safe_mode.flag .crash_restart_count gpu_3d_guard gpu_blur_guard; do
            if [ -e "$_hct_dir/$_hct_f" ]; then
                rm -f "$_hct_dir/$_hct_f" 2>/dev/null && log "Cleared the failed version's $_hct_dir/$_hct_f"
            fi
        done
    done
    if [ -e /tmp/helix-screen-safe-mode.flag ]; then
        rm -f /tmp/helix-screen-safe-mode.flag 2>/dev/null &&
            log "Cleared the failed version's /tmp/helix-screen-safe-mode.flag"
    fi
}

# helix_rollback_stop_child PID: end a guarded launch. The child launcher is
# signaled first: one still starting then starts nothing the sweep would miss.
helix_rollback_stop_child() {
    kill "$1" 2>/dev/null || true
    helix_stop_children_of "$1"
}

# Runs in the background beside one guarded launch, as a subshell of this
# launcher. $1: this launcher's PID (the watcher ends with it); $2: the child
# launcher running the new version.
helix_rollback_watch() {
    _hrw_waited=0
    _hrw_healthy=0
    while :; do
        sleep "${HELIX_ROLLBACK_POLL}"
        _hrw_waited=$((_hrw_waited + HELIX_ROLLBACK_POLL))
        kill -0 "$1" 2>/dev/null || return 0
        [ -f "$(helix_rollback_file armed)" ] || return 0
        if [ -f "$(helix_rollback_file healthy)" ]; then
            if [ -z "${HELIX_SERVICE_RESTARTS:-}" ] ||
                [ "$(cat "$(helix_rollback_file phase)" 2>/dev/null)" = "units" ]; then
                helix_rollback_finish_healthy
                return 0
            fi
            # helixscreen.service refreshes its units only when it restarts.
            # That restart waits while a job holds the machine.
            if [ "$_hrw_healthy" = "0" ]; then
                log "v${RB_TO} is healthy; restarting the service to start it with its own units"
                _hrw_healthy=1
            fi
            if [ ! -f "$(helix_rollback_file busy)" ]; then
                { echo units > "$(helix_rollback_file phase)" &&
                    helix_rollback_set_count starts 0 &&
                    rm -f "$(helix_rollback_file stops)" &&
                    touch "$(helix_rollback_file handoff)"; } 2>/dev/null || true
                rm -f "$(helix_rollback_file healthy)" 2>/dev/null || true
                helix_rollback_stop_child "$2"
                return 0
            fi
            continue
        fi
        [ -f "$(helix_rollback_file request)" ] && break
        [ "$_hrw_waited" -lt "${HELIX_ROLLBACK_WINDOW}" ] || break
    done
    _hrw_req=$(helix_rollback_file request)
    [ -f "$_hrw_req" ] || printf 'reason=timeout\n' > "$_hrw_req" 2>/dev/null || true
    log "v${RB_TO} did not come up healthy ($(helix_rollback_value "$_hrw_req" reason)); stopping it"
    helix_rollback_stop_child "$2"
}

# Set while a launch runs under the guard: the watcher's and the child
# launcher's PIDs.
RB_GUARDING=0
RB_WATCH_PID=""
RB_CHILD_PID=""

# Boot-time SIGTERM self-heal (disabled by default; the Snapmaker U1 platform
# hook opts in via HELIX_BOOT_RESPAWN_MAX). Some firmwares send helix-screen a
# single SIGTERM during the busy boot sequence; helix-screen handles SIGTERM
# with a fast _exit(0) (see graceful_quit_signal_handler), expecting a
# supervisor to respawn it. On an unsupervised SysV boot (no helix-watchdog,
# busybox init does not respawn S99 children) that one signal is permanent — and
# because helix-screen owns the WiFi association on the U1, its death leaves the
# device dark AND off-network (unreachable). We cannot tell a boot-time SIGTERM
# (exit 0) from a deliberate user quit (also exit 0) by exit code, so we
# discriminate by UPTIME: a process that dies within RESPAWN_WINDOW seconds of
# launch lost the boot race (the UI never became interactive), whereas a real
# quit happens long after boot. Respawn up to RESPAWN_MAX times. A real
# `init stop` kills THIS launcher (the cleanup trap sets HELIX_SHUTTING_DOWN), so
# the loop never fires for an intentional stop.
RESPAWN_MAX="${HELIX_BOOT_RESPAWN_MAX:-0}"
RESPAWN_WINDOW="${HELIX_BOOT_RESPAWN_WINDOW:-25}"
RESPAWN_DELAY="${HELIX_BOOT_RESPAWN_DELAY:-3}"
RESPAWN_COUNT=0

# Seed the boot-splash heartbeat right before launching helix-screen. The splash
# treats the status file as a heartbeat and, once it has seen one, stays visible
# until helix-screen signals it (SIGUSR1) when the UI is ready — covering slow
# helix-screen startup with no blank gap and a live "Starting HelixScreen… Ns"
# counter (the splash owns the elapsed count). Without a heartbeat the splash
# self-caps at 30s and can blank on a slow device whose startup exceeds it.
#
# Platforms with a Moonraker wait gate (K2, AD5M-forgex) already wrote heartbeats
# during the gate; this is the universal fallback that brings the same gap-free
# handoff to gate-less platforms (Pi, K1, CC1, AD5X, …). Re-writing the same
# "ready" line where the gate ran is harmless. Skipped when the splash is
# disabled or unavailable. Path matches splash_status_path() in helix_splash.cpp.
if [ "${HELIX_NO_SPLASH:-0}" != "1" ] && [ -n "${SPLASH_ARGS}" ]; then
    echo "Starting HelixScreen…" > "${HELIX_SPLASH_STATUS_FILE:-/tmp/helix-splash-status}" \
        2>/dev/null || true
fi

# Run main application (via watchdog if available for crash recovery)
# Note: PASSTHROUGH_ARGS is unquoted to allow word splitting (POSIX compatible)
# Use "cmd || EXIT_CODE=$?" to capture non-zero exit codes under set -e,
# allowing the crash fallback logic below to run instead of aborting the script.
while :; do
    # A launcher started as the guarded child never guards itself.
    if [ -z "${HELIX_ROLLBACK_SUPERVISOR:-}" ] && helix_rollback_armed; then
        if [ -f "$(helix_rollback_file healthy)" ] &&
            { [ -z "${HELIX_SERVICE_RESTARTS:-}" ] ||
                [ "$(cat "$(helix_rollback_file phase)" 2>/dev/null)" = "units" ]; }; then
            helix_rollback_finish_healthy
        else
            rm -f "$(helix_rollback_file healthy)" "$(helix_rollback_file stopping)"                 "$(helix_rollback_file handoff)" 2>/dev/null || true
            _rb_starts=$(($(helix_rollback_count starts) + 1))
            helix_rollback_set_count starts "$_rb_starts" || true
            if [ "$_rb_starts" -gt "${HELIX_ROLLBACK_MAX_STARTS}" ]; then
                if helix_rollback_restore too_many_starts; then
                    cd "${INSTALL_DIR}" 2>/dev/null || true
                    exec "${INSTALL_DIR}/bin/helix-launcher.sh" "$@"
                fi
                [ "${HELIX_SHUTTING_DOWN:-0}" != "1" ] || break
            else
                RB_GUARDING=1
            fi
        fi
    fi

    if [ "${RB_GUARDING}" = "1" ]; then
        log "Starting v${RB_TO} under the rollback guard (start ${_rb_starts}, $(helix_rollback_count stops) stops, window ${HELIX_ROLLBACK_WINDOW}s)"
        # Present while this guard runs; a healthy finish or a restore drops it
        # with the rest of the trial's files.
        echo "$$" > "$(helix_rollback_file guard)" 2>/dev/null || true
        EXIT_CODE=0
        # This shell's working directory is the tree it started in, which the
        # swap moved to the kept copy; the app resolves config/ against it.
        cd "${INSTALL_DIR}" 2>/dev/null || true
        # A stop that came before RB_CHILD_PID is set found no child to end.
        [ "${HELIX_SHUTTING_DOWN}" != "1" ] || { helix_rollback_refund_start; break; }
        HELIX_ROLLBACK_SUPERVISOR=$$ "${INSTALL_DIR}/bin/helix-launcher.sh" "$@" &
        RB_CHILD_PID=$!
        helix_rollback_watch $$ "${RB_CHILD_PID}" &
        RB_WATCH_PID=$!
        wait "${RB_CHILD_PID}" || EXIT_CODE=$?
        # A trap interrupts wait; the child is still ending.
        while kill -0 "${RB_CHILD_PID}" 2>/dev/null; do
            wait "${RB_CHILD_PID}" || EXIT_CODE=$?
        done
        kill "${RB_WATCH_PID}" 2>/dev/null || true
        RB_CHILD_PID=""
        RB_GUARDING=0
        if [ "${HELIX_SHUTTING_DOWN:-0}" = "1" ]; then
            if helix_rollback_marker_present; then
                helix_rollback_refund_start
                log "Stopped during the rollback window; the guard resumes on the next start"
            else
                log "Stopped after v${RB_TO} passed the rollback guard"
            fi
            break
        fi
        if [ -f "$(helix_rollback_file handoff)" ]; then
            rm -f "$(helix_rollback_file handoff)" "$(helix_rollback_file stopping)" 2>/dev/null || true
            log "Ending this launch so the service restarts v${RB_TO} with its units"
            break
        fi
        if ! helix_rollback_marker_present; then
            # Healthy and finished; the child ran its own respawn rules.
            break
        fi
        if [ ! -f "$(helix_rollback_file guard)" ]; then
            # This guard finished healthy, and the version it passed has since
            # installed the next update: a fresh install restart, guarded anew.
            log "Update installed; relaunching under the rollback guard"
            continue
        fi
        if [ ! -f "$(helix_rollback_file request)" ] && [ -f "$(helix_rollback_file stopping)" ]; then
            rm -f "$(helix_rollback_file stopping)" 2>/dev/null || true
            helix_rollback_refund_start
            log "v${RB_TO} was stopped during the rollback window; the guard resumes on the next start"
            break
        fi
        if helix_rollback_armed; then
            _rb_reason=$(helix_rollback_value "$(helix_rollback_file request)" reason)
            if helix_rollback_restore "${_rb_reason:-exit_${EXIT_CODE}}"; then
                cd "${INSTALL_DIR}" 2>/dev/null || true
                exec "${INSTALL_DIR}/bin/helix-launcher.sh" "$@"
            fi
        fi
        [ "${HELIX_SHUTTING_DOWN:-0}" != "1" ] || break
        # The marker turned unusable (a manual install replaced the kept copy)
        # or the restore failed: the marker is gone, so run what is installed.
        continue
    fi

    _run_start=$(date +%s 2>/dev/null || echo 0)
    EXIT_CODE=0
    [ "${USE_WATCHDOG}" != "1" ] || log "Starting via watchdog supervisor"
    # The trap returns here, and its sweep saw no app yet: after a stop, an app
    # started now would run with nothing left to stop it or read its healthy report.
    [ "${HELIX_SHUTTING_DOWN}" != "1" ] || break
    if [ "${USE_WATCHDOG}" = "1" ]; then
        # Watchdog supervises helix-screen and manages splash lifecycle
        # Watchdog and splash auto-detect resolution from display hardware
        # shellcheck disable=SC2086
        "${WATCHDOG_BIN}" ${SPLASH_ARGS} -- \
            "${MAIN_BIN}" ${EXTRA_FLAGS} ${PASSTHROUGH_ARGS} || EXIT_CODE=$?
    else
        # Direct launch (development, or watchdog not built)
        # shellcheck disable=SC2086
        "${MAIN_BIN}" ${EXTRA_FLAGS} ${PASSTHROUGH_ARGS} || EXIT_CODE=$?
    fi

    # Runtime crash fallback: step down exactly one rung and retry. A GPU
    # failure must not demote the board past DRM dumb buffers to fbdev — that
    # would hide a working middle rung behind a broken top one.
    RETRY_BACKEND=""
    case "${HELIX_DISPLAY_BACKEND:-}" in
        egl) RETRY_BACKEND=drm ;;
        drm) RETRY_BACKEND=fbdev ;;
    esac
    if _is_crash_exit ${EXIT_CODE} && [ -n "${RETRY_BACKEND}" ]; then
        log "helix-screen (${HELIX_DISPLAY_BACKEND}) exited with code ${EXIT_CODE}, retrying with ${RETRY_BACKEND}..."
        export HELIX_DISPLAY_BACKEND="${RETRY_BACKEND}"
        release_fbcon_for_backend "${RETRY_BACKEND}"
        if [ "${USE_WATCHDOG}" = "1" ]; then
            # shellcheck disable=SC2086
            "${WATCHDOG_BIN}" ${SPLASH_ARGS} -- \
                "${MAIN_BIN}" ${EXTRA_FLAGS} ${PASSTHROUGH_ARGS}
            EXIT_CODE=$?
        else
            # shellcheck disable=SC2086
            "${MAIN_BIN}" ${EXTRA_FLAGS} ${PASSTHROUGH_ARGS}
            EXIT_CODE=$?
        fi
        log "helix-screen (${RETRY_BACKEND}) fallback exited with code ${EXIT_CODE}"
    fi

    if [ -z "${HELIX_ROLLBACK_SUPERVISOR:-}" ] && [ "${HELIX_SHUTTING_DOWN:-0}" != "1" ] &&
        helix_rollback_marker_present; then
        # The app installed an update and the watchdog handed the restart to
        # this loop. A marker the guard cannot use still relaunches, unguarded.
        log "Update installed; relaunching under the rollback guard"
        continue
    fi

    _run_end=$(date +%s 2>/dev/null || echo 0)
    _run_uptime=$(( _run_end - _run_start ))
    if [ "${HELIX_SHUTTING_DOWN:-0}" != "1" ] \
       && [ "${RESPAWN_COUNT}" -lt "${RESPAWN_MAX}" ] \
       && [ "${_run_uptime}" -ge 0 ] \
       && [ "${_run_uptime}" -lt "${RESPAWN_WINDOW}" ]; then
        RESPAWN_COUNT=$((RESPAWN_COUNT + 1))
        log "helix-screen exited (code ${EXIT_CODE}) after ${_run_uptime}s — likely a boot-time kill; respawning (${RESPAWN_COUNT}/${RESPAWN_MAX})"
        if [ "${RESPAWN_DELAY}" -gt 0 ]; then
            sleep "${RESPAWN_DELAY}"
        fi
        continue
    fi
    break
done

log "Exiting with code ${EXIT_CODE}"
exit ${EXIT_CODE}
