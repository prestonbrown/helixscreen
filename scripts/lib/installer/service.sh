#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Module: service
# Service installation and management (systemd and SysV)
#
# Reads: INIT_SYSTEM, INSTALL_DIR, INIT_SCRIPT_DEST, SERVICE_NAME, SUDO,
#        HELIX_MOD_TREE_CANDIDATES, HELIX_HOST_INITD_DIR (stale-init sweep)

# Source guard
[ -n "${_HELIX_SERVICE_SOURCED:-}" ] && return 0
_HELIX_SERVICE_SOURCED=1

# SERVICE_NAME is defined in common.sh

# Portable in-place sed: GNU sed uses -i, BSD/macOS sed requires -i ''.
# A symlinked file is edited at its target: `sed -i` writes a new file at the
# name it is given, which would replace the link and leave the target as it
# was. Z-Mod's /etc/init.d/S80helixscreen is such a link, and Z-Mod re-creates
# it at every boot, so the boot path runs whatever the target holds.
#
# The edit runs on a mode-preserving copy in the file's directory, so the
# final mv is a rename, and replaces the file only when the copy is whole.
# BusyBox sed before 1.37 ignores write errors under -i: on a full filesystem it renames an empty file over the
# original and exits 0, which leaves an init script that boots nothing. Every
# caller passes substitutions, which keep the line count, so a copy that is
# empty or has a different line count is a failed write.
# An edit that changes nothing leaves the file untouched. Returns non-zero,
# with the file untouched, when the edit could not be made.
# Install-path callers carry on (`|| true`): a failed edit leaves the file as
# it was, never empty.
_sed_inplace() {
    local pattern=$1 file=$2 tmp lines_before bytes_before
    if [ -L "$file" ]; then
        file=$(readlink -f "$file" 2>/dev/null || echo "$file")
    fi
    # A dot name: rcS starts every /etc/init.d/S??* it finds, so a copy left
    # by a killed run must not match that.
    tmp="$(dirname "$file")/.helix-sed.$$.$(basename "$file")"
    lines_before=$(_sed_inplace_count -l "$file")
    bytes_before=$(_sed_inplace_count -c "$file")
    # The line count assumes the file ends in a newline, as every init script
    # and unit does.
    if [ -n "$lines_before" ] \
       && $SUDO cp -p "$file" "$tmp" 2>/dev/null \
       && { $SUDO sed -i "$pattern" "$tmp" 2>/dev/null \
            || $SUDO sed -i '' "$pattern" "$tmp" 2>/dev/null; } \
       && [ "$(_sed_inplace_count -l "$tmp")" = "$lines_before" ] \
       && { [ "$bytes_before" = 0 ] || [ "$(_sed_inplace_count -c "$tmp")" != 0 ]; }; then
        if $SUDO cmp -s "$tmp" "$file" 2>/dev/null; then
            $SUDO rm -f "$tmp" 2>/dev/null
            return 0
        fi
        $SUDO mv -f "$tmp" "$file" 2>/dev/null && return 0
    fi
    $SUDO rm -f "$tmp" 2>/dev/null
    log_warn "Could not edit $file (full or read-only filesystem?); left it as it was."
    return 1
}

# Echo a file's line (-l) or byte (-c) count as a bare number, read through
# SUDO; echo nothing when the file cannot be read.
_sed_inplace_count() {
    local n
    $SUDO test -r "$2" 2>/dev/null || return 0
    n=$($SUDO cat "$2" 2>/dev/null | wc "$1")
    echo $((n + 0))
}

# Fill the install-path placeholders (@@INSTALL_DIR@@, @@INSTALL_PARENT@@) in
# installed unit files. config/refresh-service-units.sh does the same on the
# device, where this library is not shipped.
# Args: UNIT_FILE...   Reads: INSTALL_DIR, SUDO
_template_install_paths() {
    local install_dir="${INSTALL_DIR:-/opt/helixscreen}" install_parent f
    install_parent="$(dirname "$install_dir")"
    for f in "$@"; do
        _sed_inplace "s|@@INSTALL_DIR@@|${install_dir}|g; s|@@INSTALL_PARENT@@|${install_parent}|g" "$f" || true
    done
}

# Fill every placeholder an installed helixscreen.service carries: the service
# user and group, the printer_data config dir it records for
# restore-user-config.sh, and the install paths (from INSTALL_DIR, as
# _template_install_paths reads it).
# Args: UNIT_FILE USER GROUP PD_HELIX_DIR
_template_service_unit() {
    _sed_inplace "s|@@HELIX_USER@@|$2|g" "$1" || true
    _sed_inplace "s|@@HELIX_GROUP@@|$3|g" "$1" || true
    _sed_inplace "s|@@HELIX_PD_HELIX@@|$(sed_escape_replacement "$4")|g" "$1" || true
    _template_install_paths "$1"
}

# The oneshot units an image install leaves behind to finish its setup on the
# printer's first boot (image.sh). They do nothing once that has run, but they
# are ours, so an uninstall or a clean reinstall removes them.
HELIX_FIRST_BOOT_UNIT="helixscreen-firstboot.service"
HELIX_FIRST_BOOT_MOONRAKER_UNIT="helixscreen-firstboot-moonraker.service"

remove_first_boot_unit() {
    local unit name
    for name in "$HELIX_FIRST_BOOT_UNIT" "$HELIX_FIRST_BOOT_MOONRAKER_UNIT"; do
        unit="${HELIX_SYSTEMD_UNIT_DIR:-/etc/systemd/system}/${name}"
        [ -f "$unit" ] || continue
        $SUDO systemctl disable "$name" 2>/dev/null || true
        $SUDO rm -f "$unit"
        log_info "Removed $name"
    done
    return 0
}

# Returns true if this process is running under the NoNewPrivileges systemd constraint.
# When helix-screen self-updates, it spawns install.sh as a child process.  The
# helixscreen.service unit has NoNewPrivileges=true, so ALL sudo calls in install.sh
# will fail.  Callers use this to skip operations that require root (service file
# copy, daemon-reload, systemctl start) and instead let update_checker_install.cpp restart
# the process via exit(0), which the watchdog treats as "restart silently".
_has_no_new_privs() {
    # Primary: check /proc/self/status (kernel 4.10+)
    if [ -r /proc/self/status ] && grep -q '^NoNewPrivs:[[:space:]]*1' /proc/self/status 2>/dev/null; then
        return 0
    fi
    # Fallback for older kernels (e.g. SonicPad 4.9): if we know this is a
    # self-update spawned from the running app, the service unit's
    # NoNewPrivileges=true is inherited — sudo will fail.
    _is_self_update
}

# _is_self_update() is defined in common.sh (sourced before this module)

# True when the init at INIT_SCRIPT_DEST is a hand-off to this install's own
# config/helixscreen.init rather than a copy of it: it names that script and
# carries no DAEMON_DIR line of its own. Z-Mod ships its S80helixscreen this way
# (ghzserg/zmod#824) and re-links /etc/init.d/S80helixscreen to it at every boot,
# so the file is Z-Mod's and the installer leaves it alone.
_init_hands_off_to_install() {
    [ -n "${INIT_SCRIPT_DEST:-}" ] && [ -f "$INIT_SCRIPT_DEST" ] || return 1
    grep -q '^DAEMON_DIR=' "$INIT_SCRIPT_DEST" 2>/dev/null && return 1
    grep -qF "${HELIX_CHROOT_DAEMON_DIR:-$INSTALL_DIR}/config/helixscreen.init" "$INIT_SCRIPT_DEST" 2>/dev/null
}

# Point the init script's DAEMON_DIR at the install root.
# On a mod host the script runs inside the chroot, where the install root may
# have a different spelling than it does on the host (see
# resolve_chroot_daemon_dir). Use the in-chroot one when we have it.
_set_init_script_daemon_dir() {
    _daemon_dir="${HELIX_CHROOT_DAEMON_DIR:-$INSTALL_DIR}"
    _sed_inplace "s|DAEMON_DIR=.*|DAEMON_DIR=\"$(_init_assignment_value "$_daemon_dir")\"|" "$INIT_SCRIPT_DEST" || true
    _set_init_script_pd_helix "$INIT_SCRIPT_DEST"
}

# Record where user config lives in an init script, beside DAEMON_DIR, so
# restore-user-config.sh finds it after a web update has removed the install
# dir. An init script without the line (an older copy) is left untouched.
# Args: $1 = init script path
_set_init_script_pd_helix() {
    grep -q '^HELIX_PD_HELIX=' "$1" 2>/dev/null || return 0
    _sed_inplace "s|^HELIX_PD_HELIX=.*|HELIX_PD_HELIX=\"$(_init_assignment_value "$(helix_pd_helix_dir)")\"|" "$1" || true
}

# A value for the inside of a double-quoted assignment in an init script and
# the replacement half of a sed command: the shell's own specials are escaped
# first, then sed's.
# Args: $1 = value
_init_assignment_value() {
    sed_escape_replacement "$(printf '%s' "$1" | sed 's/[\\"$`]/\\&/g')"
}

# Remove a HOST-side init script this install superseded. The payload's own
# init lives inside the mod's chroot; an install from the in-mod-tree root
# era wrote one on the host, and it still fires at boot. The discriminator is
# the root a script NAMES - its DAEMON_DIR line - never its filename: a
# script naming the current INSTALL_DIR is a boot path this run depends on
# (an adopted legacy root's, for one), and a script naming any other root is
# not ours to interpret. No DAEMON_DIR line, no verdict - the script stays.
# $@: every spelling of the superseded root's mod tree. The tree is reachable
# by more than one host path, and the init names whichever spelling its
# install resolved; HELIX_MOD_TREE_CANDIDATES covers the rest.
# HELIX_HOST_INITD_DIR is the test seam; nothing on a device ever sets it.
remove_superseded_host_init() {
    local _rshi_dir="${HELIX_HOST_INITD_DIR:-/etc/init.d}"
    local _rshi_roots="" _rshi_cand _rshi_init _rshi_named
    # shellcheck disable=SC2086  # word splitting is the point: a candidate path list
    for _rshi_cand in "$@" ${HELIX_MOD_TREE_CANDIDATES:-/usr/data/config/mod /opt/config/mod}; do
        [ -n "$_rshi_cand" ] || continue
        _rshi_roots="${_rshi_roots}${_rshi_cand}/.bin/helixscreen "
    done
    [ -n "$_rshi_roots" ] || return 0

    for _rshi_init in "$_rshi_dir"/*helixscreen*; do
        [ -f "$_rshi_init" ] || continue
        _rshi_named="$(sed -n 's|^DAEMON_DIR="\([^"]*\)".*|\1|p' "$_rshi_init" 2>/dev/null)"
        [ -n "$_rshi_named" ] || continue
        [ "$_rshi_named" != "$INSTALL_DIR" ] || continue
        case " $_rshi_roots" in
            *" $_rshi_named "*) ;;
            *) continue ;;
        esac
        rm -f "$_rshi_init" 2>/dev/null || $SUDO rm -f "$_rshi_init" 2>/dev/null || true
        log_success "Removed the stale init script at ${_rshi_init} (it named ${_rshi_named})"
    done
    return 0
}

_init_script_has_stale_hooks_path() {
    grep -q 'assets/config/platform/hooks\.sh' "$1" 2>/dev/null
}

# The PATH line that names only the system directories, so a tool installed
# under Entware's /opt/bin (git with k2-improvements) is unreachable.
_init_script_has_bare_path_line() {
    grep -qxF 'export PATH="/usr/sbin:/usr/bin:/sbin:/bin:${PATH:-}"' "$1" 2>/dev/null
}

# Fix known-broken lines in an already-deployed init script.
#
# Init scripts shipped before 2026-04-20 sourced platform hooks from
# ${DAEMON_DIR}/assets/config/platform/hooks.sh, but the installer (and the
# deploy makefile) write hooks to ${DAEMON_DIR}/platform/hooks.sh.  Result:
# platform_stop_competing_uis() silently stays a no-op there. A bare PATH
# line (_init_script_has_bare_path_line) leaves Entware's tools unreachable.
#
# Self-update deliberately skips copying the init script to preserve
# platform customizations (#314), so a pure source-tree fix can't reach
# already-installed users.  Each surgical sed rewrites only its one
# known-broken line; anything else the platform may have customized
# is left alone.
#
# A directory check_service_dest_space found unwritable (SERVICE_DEST_WRITE_FAILED)
# gets no edits: the script there keeps working as it is.
_migrate_init_script_lines() {
    local init_script="${INIT_SCRIPT_DEST:-}"
    [ -n "$init_script" ] && [ -f "$init_script" ] || return 0
    if [ "${SERVICE_DEST_WRITE_FAILED:-0}" = 1 ]; then
        log_info "Leaving $init_script as it is: its directory refused a test write"
        return 0
    fi
    if _init_script_has_stale_hooks_path "$init_script"; then
        log_info "Migrating stale PLATFORM_HOOKS path in $init_script"
        _sed_inplace 's|assets/config/platform/hooks\.sh|platform/hooks.sh|' "$init_script" || true
    fi
    if _init_script_has_bare_path_line "$init_script"; then
        log_info "Adding the add-on tool directories to PATH in $init_script"
        _sed_inplace 's|^export PATH="/usr/sbin:/usr/bin:/sbin:/bin:${PATH:-}"$|export PATH="/usr/sbin:/usr/bin:/sbin:/bin:${PATH:-}:/usr/local/bin:/opt/bin:/opt/sbin"|' "$init_script" || true
    fi
}

# True when this run must write the SysV init script: a fresh install, a
# self-update with no script installed, or a self-update whose
# install_service_sysv must edit the installed script (a root migration
# repointing DAEMON_DIR, or the stale hooks path). The bare PATH line is
# rewritten when the directory takes the write and left as it is when not:
# every script installed before it changed carries that line, so requiring
# the write would stop a self-update on a full or read-only init dir.
_self_update_needs_service_write() {
    _is_self_update || return 0
    [ -n "${INIT_SCRIPT_DEST:-}" ] && [ -f "$INIT_SCRIPT_DEST" ] || return 0
    [ -z "${MIGRATE_FROM_DIR:-}" ] || return 0
    _init_script_has_stale_hooks_path "$INIT_SCRIPT_DEST"
}

# Install service (dispatcher)
# Calls install_service_systemd or install_service_sysv based on INIT_SYSTEM
install_service() {
    local platform=$1

    # A mod host installs its service like any other SysV host: the mod does
    # not start the payload, so the installer owns its own lifecycle.
    # set_install_paths has already pointed INIT_SCRIPT_DEST at the mod
    # chroot's /etc/init.d, which is where the mod's start.sh looks.
    if [ "$platform" = "snapmaker-u1" ]; then
        install_service_snapmaker_u1
        return
    fi

    if image_ships_helixscreen_units "$platform"; then
        log_info "This firmware ships HelixScreen's service: keeping its units"
        return 0
    fi

    if [ "$INIT_SYSTEM" = "systemd" ]; then
        install_service_systemd
    else
        install_service_sysv
        # K2 (procd) needs an extra shim — see install_procd_shim_k2.
        # Non-fatal on purpose: by this point the stock UI is already
        # stopped and nothing of ours has started, so an abort would leave
        # the device with no UI at all — strictly worse than the incomplete
        # boot entry the function just detected and logged. The session UI
        # still comes up via start_service.
        if [ "$platform" = "k2" ]; then
            install_procd_shim_k2 || {
                log_error "K2 procd shim not verified — the UI will not autostart at boot"
                log_error "Manual fix: $SUDO /etc/init.d/helixscreen enable"
            }
        fi
    fi
}

# True when $1 is an rc.common script: its first line names /etc/rc.common,
# the shebang rc.common dispatches and a plain SysV script does not carry.
# read and case are shell builtins, so the check needs no external applet.
# A missing, unreadable or empty file answers non-zero (an empty first
# line is not a shebang).
is_rc_common_script() {
    local first
    IFS= read -r first 2>/dev/null < "$1" || return 1
    case "$first" in
        */etc/rc.common*) return 0 ;;
        *) return 1 ;;
    esac
}

# True when the rc.d link $1 points at $2. Silent; a missing link is false.
_rcd_link_points_at() {
    [ "$($SUDO readlink "$1" 2>/dev/null || true)" = "$2" ]
}

# Verify one rc.d boot link points where rc.common's `enable` puts it. A
# mismatch — including a missing link — is a failed boot entry; the caller
# has already run `enable`, so the manual fix is to run it again by hand.
_verify_rcd_link() {
    local link="$1" expected="$2" script="$3"
    if ! _rcd_link_points_at "$link" "$expected"; then
        log_error "$link -> '$($SUDO readlink "$link" 2>/dev/null || true)' (expected '$expected')"
        log_error "The rc.d boot entry is incomplete; Manual fix: $SUDO $script enable"
        return 1
    fi
    return 0
}

# True when rc.d already holds exactly the boot links `enable` makes for
# <name>: S<start>, plus K<stop> when STOP is declared, each pointing at
# ../init.d/<name>, and no other S??/K?? entry for the name.
_rcd_links_current() {
    local name="$1" start="$2" stop="$3" entries
    # Expanded as root for the same reason as enable_and_verify_rcd's rm.
    entries="$($SUDO sh -c "for f in /etc/rc.d/S??\"$name\" /etc/rc.d/K??\"$name\"; do
        if [ -e \"\$f\" ] || [ -L \"\$f\" ]; then printf '%s ' \"\$f\"; fi; done" 2>/dev/null)"
    [ "${entries% }" = "/etc/rc.d/S${start}${name}${stop:+ /etc/rc.d/K${stop}${name}}" ] || return 1
    _rcd_link_points_at "/etc/rc.d/S${start}${name}" "../init.d/$name" || return 1
    [ -z "$stop" ] || _rcd_link_points_at "/etc/rc.d/K${stop}${name}" "../init.d/$name"
}

# The START=/STOP= slot a script declares, as bare digits; prints it and
# returns 0, or returns 1 when nothing parseable remains. rc.common reads
# these directives by sourcing the script, where comments and quotes never
# survive — this reads without executing anything, so it strips what
# sourcing would have discarded: a trailing comment, surrounding quotes,
# CR from a CRLF edit, stray spaces. A duplicated directive keeps its
# newline and fails the digit check rather than silently picking a winner.
_rcd_slot() {
    local directive="$1" script="$2" value
    value="$(sed -n "s/^${directive}=//p" "$script" 2>/dev/null | tr -d '\r \t')"
    value="${value%%#*}"
    value="${value#\"}" ; value="${value%\"}"
    value="${value#\'}" ; value="${value%\'}"
    case "$value" in
        ''|*[!0-9]*) return 1 ;;
        *) printf '%s\n' "$value" ;;
    esac
}

# Enable an rc.common init script and verify the rc.d boot links it made.
#
# rc.common's `enable` writes relative links /etc/rc.d/S${START}<name> and
# K${STOP}<name> (START/STOP read from the script itself) and exits 0 when
# at least ONE link was made — so a partial enable (the S link without its
# K link, say) reads as success and leaves the boot entry silently
# incomplete. Drop the script's existing S??/K?? links first (an older
# install may have used a different two-digit slot — the same space
# rc.common's own disable globs), run `enable`, then verify each link by
# readlink against ../init.d/<name>.
#
# START is required: it is the boot slot, and without it rc.common makes
# no S link — there is no boot entry to verify. STOP is verified when
# declared: rc.common makes no K link without one, and this helper also
# runs against stock firmware scripts we do not author, so an absent or
# unparseable STOP downgrades to a warning and an S-only verification
# instead of failing the enable.
enable_and_verify_rcd() {
    local script="$1"
    local name start stop

    name="$(basename "$script")"

    # A missing or unreadable script must not be diagnosed as a directive
    # problem: the operator would be sent to edit a file that does not
    # exist while the real fault is the copy step or permissions.
    if [ ! -f "$script" ]; then
        log_error "$script: not found at verification time"
        log_error "The copy step failed; Manual fix: check the install logs above"
        return 1
    fi
    if [ ! -r "$script" ]; then
        log_error "$script: not readable — cannot verify its rc.d boot entry"
        return 1
    fi

    if ! start="$(_rcd_slot START "$script")"; then
        log_error "unparseable START= in $script (expected a two-digit slot)"
        log_error "Manual fix: set START=<nn> to a plain number in $script"
        return 1
    fi
    if ! stop="$(_rcd_slot STOP "$script")"; then
        log_warn "$name: no parseable STOP= in $script — the shutdown half of the boot entry is left unverified"
        stop=""
    fi

    # Rewriting links that already verify gains nothing, and on a full or
    # read-only overlay the remove can succeed where `enable` then fails.
    if _rcd_links_current "$name" "$start" "$stop"; then
        log_info "$name: rc.d boot links already current (S${start}${name}${stop:+ K${stop}${name}})"
        return 0
    fi

    # The glob must expand as root: an unprivileged shell cannot read
    # /etc/rc.d, the pattern would reach rm literally, and rm -f on the
    # literal name removes nothing without a sound.
    $SUDO sh -c "rm -f /etc/rc.d/S??\"$name\" /etc/rc.d/K??\"$name\"" \
        || log_warn "$name: could not drop a stale rc.d link; a duplicate boot entry may remain"

    if ! $SUDO "$script" enable; then
        log_error "$name: enable failed — the rc.d boot entry was not installed"
        log_error "Manual fix: $SUDO $script enable"
        return 1
    fi

    _verify_rcd_link "/etc/rc.d/S${start}${name}" "../init.d/$name" "$script" || return 1
    if [ -n "$stop" ]; then
        _verify_rcd_link "/etc/rc.d/K${stop}${name}" "../init.d/$name" "$script" || return 1
    fi

    log_info "$name: rc.d boot links verified (S${start}${name}${stop:+ K${stop}${name}})"
    return 0
}

# K2 (Tina Linux / procd) boot-dispatches init scripts carrying the
# `#!/bin/sh /etc/rc.common` shebang; a DEPEND directive is optional for
# boot dispatch. Our shared SysV-style S99helixscreen has no such shebang,
# so on K2 install a tiny procd-compatible /etc/init.d/helixscreen shim
# that delegates every action to the real SysV script, and repoint the
# rc.d entry at it: a link straight at the SysV script names a file rc.common
# will not dispatch.
install_procd_shim_k2() {
    local shim_src="${INSTALL_DIR}/config/helixscreen-k2-procd-shim.sh"
    local shim_dest="/etc/init.d/helixscreen"

    if [ ! -x /etc/rc.common ]; then
        log_warn "K2 procd shim: /etc/rc.common not found — skipping (boot autostart will not work)"
        return 0
    fi

    if [ ! -f "$shim_src" ]; then
        log_error "K2 procd shim source missing: $shim_src"
        log_error "The release package may be incomplete."
        log_error "Recovery: re-run the installer to download a fresh copy:"
        log_error "  curl -fsSL https://releases.helixscreen.org/install.sh | sh -s -- --update"
        return 1
    fi

    # The shim sits on the root overlay, which may be full: copy beside it and
    # rename over it, so a failed write never truncates a working boot entry.
    if [ -f "$shim_dest" ] && cmp -s "$shim_src" "$shim_dest"; then
        log_info "K2 procd boot shim already current"
    else
        log_info "Installing K2 procd boot shim..."
        local shim_tmp="${shim_dest}.new.$$"
        if ! { $SUDO cp "$shim_src" "$shim_tmp" 2>/dev/null && $SUDO chmod +x "$shim_tmp" \
               && $SUDO mv -f "$shim_tmp" "$shim_dest"; }; then
            $SUDO rm -f "$shim_tmp" 2>/dev/null || true
            if [ ! -f "$shim_dest" ]; then
                log_error "Could not write the K2 procd shim to $shim_dest"
                return 1
            fi
            log_warn "Could not write the K2 procd shim (filesystem full or read-only); the existing $shim_dest is kept"
        fi
    fi

    # Drop any rc.d entry an older install left, then verify the fresh pair.
    enable_and_verify_rcd "$shim_dest" || return 1

    log_success "Installed K2 procd shim at $shim_dest (boot symlink verified)"
}

# K2 web-server carve-out (prestonbrown/helixscreen#1617). The runtime hook
# runs `/etc/init.d/app stop` + `disable`: stop kills any running
# web-server (killall -9 in the stock app's stop_service, ours included,
# even with the app already stopped) while disable only removes the app's
# rc.d links. The hook therefore restores the carve-out at the end of every
# HelixScreen start, through the rc.common procd script this installs at
# /etc/init.d/helix-k2-webserver — the service-shaped starter and
# supervisor whose registered instance procd respawns. Its rc.d boot entry
# is belt-and-braces next to the hook's restore.
#
# INSTALL half: runs BEFORE start_service, so the hook's first
# platform_stop_competing_uis finds the script and the procd instance is
# registered from the first launch (the hook's bare-launch fallback then
# stays unreachable for shipped payloads; it exists for degraded installs
# that never got this script). No-op when the stock app service is absent
# (a firmware without the stock set has nothing to carve out of) or when
# procd's rc.common is missing. The START half is
# start_k2_webserver_backend, which runs after start_service.
install_k2_webserver_backend() {
    [ "${1:-}" = "k2" ] || return 0

    if [ ! -f /etc/init.d/app ]; then
        log_info "No stock /etc/init.d/app on this host; skipping web-server carve-out"
        return 0
    fi

    if [ ! -x /etc/rc.common ]; then
        log_warn "K2 web-server carve-out: /etc/rc.common not found — skipping"
        return 0
    fi

    local src="${INSTALL_DIR}/config/k2-webserver.init"
    local dest="/etc/init.d/helix-k2-webserver"

    if [ ! -f "$src" ]; then
        log_warn "k2-webserver.init missing from ${INSTALL_DIR}/config (the payload being installed may predate prestonbrown/helixscreen#1617); the web-server carve-out will not survive reboot"
        return 0
    fi

    # A single sudo cp, like the shim's copy: /etc/init.d is root-owned
    # and the carve-out has no non-root install path that could write it.
    # The guard is load-bearing: main.sh calls this function as
    # `... || log_warn`, and under set -e an || context does not abort —
    # an unguarded cp failure would fall through to the ledger write and
    # the enable below. chmod stays non-fatal: without +x the rc.common
    # shebang cannot execute, and `enable` below surfaces that loudly.
    $SUDO cp "$src" "$dest" || {
        log_warn "Could not install $dest; the web-server carve-out will not survive reboot"
        return 0
    }
    $SUDO chmod +x "$dest" || log_warn "chmod failed on $dest"

    # Record the script for uninstall BEFORE any step below can fail: a
    # carve-out left on disk without its ledger entry survives uninstall as
    # an orphan competing with the restored stock UI.
    record_disabled_service "sysv-created" "$dest"

    # Drop any rc.d entry an older install left, then verify the fresh pair.
    enable_and_verify_rcd "$dest" || return 1

    log_info "Installed K2 web-server carve-out: $dest (boot symlink verified)"
    return 0
}

# START half of the carve-out install: bring web-server up for the current
# session, AFTER start_service. The service start's hook already ran
# platform_stop_competing_uis — its app stop took whatever web-server was
# live down, and its own restore brings the carve-out back — so this
# explicit start is belt-and-braces for paths that bypass the hook (a
# degraded install whose hook was never copied, say). A failed start is
# logged, not fatal: procd respawns a registered instance, and the verified
# boot entry brings it up at the next boot. No-op when the carve-out script
# is not installed.
start_k2_webserver_backend() {
    [ "${1:-}" = "k2" ] || return 0

    if [ ! -x /etc/init.d/helix-k2-webserver ]; then
        return 0
    fi

    if ! $SUDO /etc/init.d/helix-k2-webserver start 2>/dev/null; then
        log_warn "K2 web-server carve-out: start failed; procd respawn or the next boot brings it up"
    fi
    return 0
}

install_service_snapmaker_u1() {
    log_info "Configuring Snapmaker U1 autostart..."

    # --- Fix DAEMON_DIR in the init script (U1 keeps it in-place, not /etc/init.d/) ---
    local init_script="${INSTALL_DIR}/config/helixscreen.init"
    if [ ! -f "$init_script" ]; then
        log_error "Init script not found: $init_script"
        exit 1
    fi
    chmod +x "$init_script"
    _sed_inplace "s|DAEMON_DIR=.*|DAEMON_DIR=\"$(_init_assignment_value "$INSTALL_DIR")\"|" "$init_script" || true
    _set_init_script_pd_helix "$init_script"

    # --- Patch S99screen to delegate to helixscreen.init on boot ---
    if [ -f "${INSTALL_DIR}/scripts/snapmaker-u1-setup-autostart.sh" ]; then
        local autostart_rc=0
        bash "${INSTALL_DIR}/scripts/snapmaker-u1-setup-autostart.sh" "${INSTALL_DIR}" || autostart_rc=$?
        if [ "$autostart_rc" -eq 3 ]; then
            # The script printed why: SSH would not survive the stock screen
            # being switched off. It changed nothing, so the stock screen stays.
            log_error "Install stopped before switching off the stock screen."
            exit 1
        elif [ "$autostart_rc" -ne 0 ]; then
            log_error "Snapmaker U1 autostart configuration failed."
            log_error "Ensure /oem and /etc/init.d are writable."
            exit 1
        fi
    else
        log_error "Snapmaker U1 autostart script not found at ${INSTALL_DIR}/scripts/snapmaker-u1-setup-autostart.sh"
        log_error "The release package may be incomplete."
        log_error "Recovery: re-run the installer to download a fresh copy:"
        log_error "  curl -fsSL https://releases.helixscreen.org/install.sh | sh -s -- --update"
        exit 1
    fi
}

# Install systemd service
install_service_systemd() {
    # During self-update, the main service file is already installed and may
    # contain platform customizations (#314) — don't overwrite it.
    # BUT: always update the update-watcher units (path + oneshot service).
    # They have no platform customizations and older versions had a PathExists
    # bug that causes an infinite restart loop after any update.
    if _is_self_update; then
        log_info "Skipping main service file install (self-update; preserving customizations)"
        update_watcher_if_stale
        return 0
    fi

    log_info "Installing systemd service..."

    local service_src="${INSTALL_DIR}/config/helixscreen.service"
    local service_dest="/etc/systemd/system/${SERVICE_NAME}.service"

    if [ ! -f "$service_src" ]; then
        log_error "Service file not found: $service_src"
        log_error "The release package may be incomplete."
        log_error "Recovery: re-run the installer to download a fresh copy:"
        log_error "  curl -fsSL https://releases.helixscreen.org/install.sh | sh -s -- --update"
        exit 1
    fi

    # Under NoNewPrivileges (self-update spawned by helix-screen), sudo is blocked and
    # /etc/systemd/system/ is read-only in the service's mount namespace.  The service
    # is already installed and correct — skip reinstall.  The process restart is handled
    # by update_checker_install.cpp calling exit(0) after install.sh succeeds.
    if _has_no_new_privs; then
        if [ -f "$service_dest" ]; then
            log_info "Skipping service reinstall (NoNewPrivileges; already installed)"
            return 0
        fi
        log_error "Service not installed and NoNewPrivileges prevents installation"
        exit 1
    fi

    $SUDO cp "$service_src" "$service_dest"

    # KLIPPER_GROUP is the user's actual primary group (resolved via id -gn);
    # falling back to KLIPPER_USER breaks the QIDI Q2, where the `mks` user
    # has no `mks` group and systemd refuses to spawn the unit.
    _template_service_unit "$service_dest" "${KLIPPER_USER:-root}" \
        "${KLIPPER_GROUP:-${KLIPPER_USER:-root}}" "$(helix_pd_helix_dir)"

    if ! run_logged $SUDO systemctl daemon-reload; then
        log_error "Failed to reload systemd daemon."
        exit 1
    fi

    # Install update watcher (restarts helixscreen after Moonraker web-type update)
    # Workaround for mainsail-crew/mainsail#2444: type: web lacks managed_services
    install_update_watcher_systemd

    log_success "Installed systemd service"
}

# During self-update, check if the deployed update-watcher path unit has the
# old PathExists directive (which causes infinite restart loops) and fix it.
# The watcher units have no platform customizations, only install-path placeholders.
# Under NoNewPrivileges we can't write to /etc/systemd/system/ or run
# systemctl daemon-reload, so we rely on helixscreen-update.service's
# ExecStart script to refresh the main service file on next Moonraker update.
# However, the PATH unit itself won't get refreshed that way, so we attempt
# a direct fix here and fall back to a warning if permissions block it.
update_watcher_if_stale() {
    local path_dest="/etc/systemd/system/helixscreen-update.path"
    local svc_dest="/etc/systemd/system/helixscreen-update.service"

    # Only relevant on systemd with the watcher installed
    [ "$INIT_SYSTEM" = "systemd" ] || return 0
    [ -f "$path_dest" ] || return 0

    # Detect staleness: PathExists bug (restart loop), missing sentinel check
    # (self-update double-trigger #536), or missing refresh-service-units.sh.
    local stale=false reason=""
    if grep -q '^PathExists=' "$path_dest" 2>/dev/null; then
        stale=true reason="PathExists bug (restart loop)"
    elif [ -f "$svc_dest" ] && ! grep -q 'self_restart_sentinel' "$svc_dest" 2>/dev/null; then
        stale=true reason="missing self-update sentinel check (#536)"
    elif [ -f "$svc_dest" ] && ! grep -q 'refresh-service-units' "$svc_dest" 2>/dev/null; then
        stale=true reason="missing service file refresh"
    fi

    if ! $stale; then
        log_info "Update watcher units are current"
        return 0
    fi

    log_warn "Stale update watcher units: $reason"

    local path_src="${INSTALL_DIR}/config/helixscreen-update.path"
    local svc_src="${INSTALL_DIR}/config/helixscreen-update.service"
    local install_dir="${INSTALL_DIR:-/opt/helixscreen}"

    if _has_no_new_privs; then
        # Can't write to /etc/systemd/system/ under NoNewPrivileges.
        # Attempt in-place fixes — may fail under ProtectSystem=strict.
        local fixed=false
        if grep -q '^PathExists=' "$path_dest" 2>/dev/null; then
            sed -i 's/^PathExists=/PathChanged=/' "$path_dest" 2>/dev/null && fixed=true
        fi
        if [ -f "$svc_src" ] && [ -f "$svc_dest" ]; then
            if cp "$svc_src" "$svc_dest" 2>/dev/null; then
                # sudo is blocked under NoNewPrivileges, so write directly.
                ( SUDO=""; _template_install_paths "$svc_dest" )
                fixed=true
            fi
        fi
        if $fixed; then
            log_success "Updated watcher units (best-effort under NoNewPrivileges)"
        else
            log_warn "Cannot update watcher units under NoNewPrivileges."
            log_warn "Fix: sudo ${install_dir}/config/refresh-service-units.sh"
        fi
        return 0
    fi

    # Have sudo access — do a full replacement
    if [ -f "$path_src" ] && [ -f "$svc_src" ]; then
        $SUDO cp "$path_src" "$path_dest"
        $SUDO cp "$svc_src" "$svc_dest"
        _template_install_paths "$path_dest" "$svc_dest"
        run_logged $SUDO systemctl daemon-reload || true
        run_logged $SUDO systemctl restart helixscreen-update.path || true
        log_success "Updated watcher units ($reason)"
    fi
}

# Install systemd path unit that restarts helixscreen after Moonraker extracts an update
install_update_watcher_systemd() {
    local path_src="${INSTALL_DIR}/config/helixscreen-update.path"
    local svc_src="${INSTALL_DIR}/config/helixscreen-update.service"
    local path_dest="/etc/systemd/system/helixscreen-update.path"
    local svc_dest="/etc/systemd/system/helixscreen-update.service"

    if [ ! -f "$path_src" ] || [ ! -f "$svc_src" ]; then
        log_info "Update watcher units not found, skipping"
        return 0
    fi

    $SUDO cp "$path_src" "$path_dest"
    $SUDO cp "$svc_src" "$svc_dest"
    _template_install_paths "$path_dest" "$svc_dest"

    run_logged $SUDO systemctl daemon-reload
    run_logged $SUDO systemctl enable helixscreen-update.path || true
    run_logged $SUDO systemctl start helixscreen-update.path || true

    log_info "Installed update watcher (helixscreen-update.path)"
}

# Install SysV init script
install_service_sysv() {
    # During self-update, the init script is already installed and correct.
    # Overwriting it destroys platform customizations (ZMOD, Klipper Mod) (#314).
    if _is_self_update; then
        log_info "Skipping init script install (self-update; already installed)"
        _migrate_init_script_lines
        # A migration is the one case where the installed script names a tree
        # that is about to stop existing. Rewrite that single line rather than
        # copying the script, so platform customizations survive (#314).
        # By this point the payload at INSTALL_DIR is already complete, so the
        # boot path never names a directory without an install in it.
        if [ -n "${MIGRATE_FROM_DIR:-}" ] && [ -n "${INIT_SCRIPT_DEST:-}" ] \
           && [ -f "$INIT_SCRIPT_DEST" ] && ! _init_hands_off_to_install; then
            log_info "Repointing DAEMON_DIR at ${INSTALL_DIR}"
            _set_init_script_daemon_dir
        fi
        return 0
    fi

    log_info "Installing SysV init script..."

    local init_src="${INSTALL_DIR}/config/helixscreen.init"

    if [ ! -f "$init_src" ]; then
        log_error "Init script not found: $init_src"
        log_error "The release package may be incomplete."
        log_error "Recovery: re-run the installer to download a fresh copy:"
        log_error "  curl -fsSL https://releases.helixscreen.org/install.sh | sh -s -- --update"
        exit 1
    fi

    if _init_hands_off_to_install; then
        log_info "Init script at $INIT_SCRIPT_DEST runs this install's own; leaving it"
        return 0
    fi

    # Use the dynamically set INIT_SCRIPT_DEST (varies by firmware).
    # The mod chroot's /etc/init.d does not exist until we create it.
    $SUDO mkdir -p "$(dirname "$INIT_SCRIPT_DEST")"
    $SUDO cp "$init_src" "$INIT_SCRIPT_DEST"
    $SUDO chmod +x "$INIT_SCRIPT_DEST"

    _set_init_script_daemon_dir

    log_success "Installed SysV init script at $INIT_SCRIPT_DEST"
}

# Start service (dispatcher)
# Calls start_service_systemd or start_service_sysv based on INIT_SYSTEM.
# Snapmaker U1 uses its own init script path (patched S99screen, not S99helixscreen).
start_service() {
    local platform=${1:-}

    # Keyed on the HOST CAPABILITY, not on --mod-payload: a plain install at
    # an operator-chosen INSTALL_DIR on a mod host runs the whole install and
    # would otherwise die here at start_service_sysv's missing-init-script
    # exit - after which the error names a script this host never had and the
    # .old backups sit uncollected. The installed service runs inside the
    # mod's chroot (on the AD5X the binary only loads against the chroot's
    # glibc), so a payload install that replaced a running UI starts it there;
    # anything else waits for the mod's boot.
    if [ "${HOST_SERVICE_MECHANISM:-}" = "mod-managed" ]; then
        if mod_payload_restarts_ui; then
            start_service_mod_chroot
        else
            log_info "mod host: the UI starts from the chroot at boot; not starting now"
        fi
        return 0
    fi

    if [ "$platform" = "snapmaker-u1" ]; then
        start_service_snapmaker_u1
        return
    fi

    if [ "$INIT_SYSTEM" = "systemd" ]; then
        start_service_systemd
    else
        start_service_sysv
    fi
}

# Whether this payload install restarts the UI now rather than at the mod's
# next boot: only when it replaces a HelixScreen that was running, stopped by
# this run's update step or still up (--local without --update). The display
# is then already ours, so the start needs nothing from the boot sequence. A
# fresh install waits for the reboot: the mod's display mode and the stock
# UI it disabled only settle at boot. A self-update counts as restarting, by
# the app's own watchdog.
#
# An adopted legacy root (the AD5M's /opt/helixscreen) is left to the reboot:
# it boots from the host's own S90, which the chroot's script cannot reach,
# and that script predates this installer run. A root whose binary the chroot
# cannot reach waits too, since the chroot's init script exits 0 for start
# and status alike when its DAEMON_DIR does not resolve there.
mod_payload_restarts_ui() {
    [ "${HELIX_MOD_PAYLOAD:-}" = "1" ] || return 1
    [ -n "${HOST_MOD_CHROOT:-}" ] || return 1
    case "${INIT_SCRIPT_DEST:-}" in
        "$HOST_MOD_CHROOT/etc/init.d/"*) ;;
        *) return 1 ;;
    esac
    if [ -n "${HOST_LEGACY_INSTALL_ROOT:-}" ] && [ "${INSTALL_DIR:-}" = "$HOST_LEGACY_INSTALL_ROOT" ]; then
        return 1
    fi
    [ -x "${HOST_MOD_CHROOT}${HELIX_CHROOT_DAEMON_DIR:-$INSTALL_DIR}/bin/helix-screen" ] || return 1
    [ "${HELIX_UI_START_FAILED:-}" = "1" ] && return 1
    _is_self_update && return 0
    [ "${HELIX_UI_WAS_RUNNING:-}" = "1" ] || pidof helix-screen >/dev/null 2>&1
}

# Run the payload's init script the way the mod's boot does: inside the chroot,
# where the binary's libraries live. Run from inside the chroot already, the
# script's host path is its own.
_mod_chroot_init() { # action
    if [ "${HOST_CHROOT_STATE:-}" = "inside" ]; then
        $SUDO "$INIT_SCRIPT_DEST" "$1"
    else
        $SUDO chroot "$HOST_MOD_CHROOT" "/etc/init.d/$(basename "$INIT_SCRIPT_DEST")" "$1"
    fi
}

# Start (or restart) the payload's UI through the mod's chroot. Only a
# helix-screen process confirms the start: the init script's exit status and
# its status action can both read 0 with nothing running. A start that is not
# confirmed is not fatal: the files are installed and the mod starts them at
# boot, so the summary asks for a reboot instead (HELIX_UI_START_FAILED).
start_service_mod_chroot() {
    if _is_self_update; then
        log_info "Skipping service start (self-update; restart via watchdog)"
        return 0
    fi

    local action=start
    if pidof helix-screen >/dev/null 2>&1; then
        log_info "HelixScreen is already running -- restarting to load the new version..."
        action=restart
    fi
    log_info "Starting HelixScreen inside the mod's chroot..."

    # The init script's start returns before the UI launches: its forked
    # supervisor first waits for the framebuffer (up to 10s on the AD5X). Its
    # exit status is no verdict either way: a script that cannot write its pid
    # file exits non-zero after the supervisor is already running.
    if [ ! -x "$INIT_SCRIPT_DEST" ]; then
        log_warn "HelixScreen did not start: $INIT_SCRIPT_DEST is not executable."
    else
        _mod_chroot_init "$action" || log_info "The init script's $action reported a failure; waiting for the UI anyway"
        local _waited=0
        while [ "$_waited" -lt 20 ]; do
            sleep 1
            _waited=$((_waited + 1))
            if pidof helix-screen >/dev/null 2>&1; then
                # shellcheck disable=SC2034  # consumed by plan.sh (print_reboot_note)
                HELIX_UI_CONFIRMED=1
                log_success "HelixScreen is running!"
                return 0
            fi
        done
        log_warn "HelixScreen did not appear within ${_waited}s of its start in the mod's chroot."
    fi
    # shellcheck disable=SC2034  # consumed by plan.sh (print_summary)
    HELIX_UI_START_FAILED=1
    log_warn "It starts at the next boot. Check logs: ${INSTALL_DIR}/logs/launcher.log"
}

# Start service (Snapmaker U1)
# The U1 patches /etc/init.d/S99screen to delegate to helixscreen.init;
# there is no standalone S99helixscreen init script.
start_service_snapmaker_u1() {
    if _is_self_update; then
        log_info "Skipping service start (self-update; restart via watchdog)"
        return 0
    fi

    log_info "Starting HelixScreen (Snapmaker U1)..."

    local init_src="${INSTALL_DIR}/config/helixscreen.init"
    if [ ! -x "$init_src" ]; then
        chmod +x "$init_src" 2>/dev/null || true
    fi

    if [ ! -x "$init_src" ]; then
        log_error "Init script not found or not executable: $init_src"
        log_error "The release package may be incomplete."
        log_error "Recovery: re-run the installer to download a fresh copy:"
        log_error "  curl -fsSL https://releases.helixscreen.org/install.sh | sh -s -- --update"
        exit 1
    fi

    # A plain "start" is a no-op when an instance is already up, which would
    # leave the OLD (pre-upgrade) binary running while we report success
    # (prestonbrown/helixscreen#1106). Restart so the new binary takes over.
    local action=start
    if pidof helix-screen >/dev/null 2>&1; then
        log_info "HelixScreen is already running -- restarting to load the new version..."
        action=restart
    fi

    if ! $SUDO "$init_src" "$action"; then
        log_error "Failed to start HelixScreen."
        log_error "Check logs: launcher.log in /var/log/helixscreen, in the state dir's logs/ (for example /usr/data/helixscreen-state/logs), or in ${INSTALL_DIR}/logs"
        exit 1
    fi

    # Wait for service to start (may be slow on embedded hardware)
    local _
    for _ in 1 2 3 4 5; do
        sleep 1
        if pidof helix-screen >/dev/null 2>&1; then
            log_success "HelixScreen is running!"
            return
        fi
    done
    log_warn "Service may still be starting..."
    log_warn "Check logs: launcher.log in /var/log/helixscreen, in the state dir's logs/ (for example /usr/data/helixscreen-state/logs), or in ${INSTALL_DIR}/logs"
}

_enable_helixscreen_unit() {
    # shellcheck disable=SC2086
    if ! run_logged $SUDO systemctl enable "$SERVICE_NAME"; then
        log_error "Failed to enable ${SERVICE_NAME} service."
        return 1
    fi
}

# Start service (systemd)
start_service_systemd() {
    log_info "Enabling and starting HelixScreen (systemd)..."

    # Under NoNewPrivileges, systemctl is blocked.  The restart is handled by
    # update_checker_install.cpp: it calls exit(0) after we return, which the watchdog
    # treats as "normal exit — restart silently".
    if _has_no_new_privs; then
        log_info "Skipping service start (NoNewPrivileges; restart via watchdog)"
        return 0
    fi

    _enable_helixscreen_unit || exit 1

    # "systemctl start" is a no-op when the service is already active, which
    # would leave the OLD (pre-upgrade) binary running while we report success
    # (prestonbrown/helixscreen#1106). Restart so the new binary takes over.
    local action=start
    if systemctl is-active --quiet "$SERVICE_NAME"; then
        log_info "HelixScreen is already running -- restarting to load the new version..."
        action=restart
    fi

    if ! run_logged $SUDO systemctl "$action" "$SERVICE_NAME"; then
        log_error "Failed to start ${SERVICE_NAME} service."
        log_error "Check logs with: sudo journalctl -u ${SERVICE_NAME} -n 50"
        exit 1
    fi

    # Wait for service to start (may be slow on embedded hardware)
    local _
    for _ in 1 2 3 4 5; do
        sleep 1
        if systemctl is-active --quiet "$SERVICE_NAME"; then
            log_success "HelixScreen is running!"
            return
        fi
    done
    log_warn "Service may still be starting..."
    log_warn "Check status with: systemctl status $SERVICE_NAME"
}

# Start service (SysV init)
start_service_sysv() {
    # During in-app self-update, the watchdog handles the restart via _exit(0).
    # Starting a second instance here would race with the still-running process.
    if _is_self_update; then
        log_info "Skipping service start (self-update; restart via watchdog)"
        return 0
    fi

    log_info "Starting HelixScreen (SysV init)..."

    if [ ! -x "$INIT_SCRIPT_DEST" ]; then
        log_error "Init script not executable: $INIT_SCRIPT_DEST"
        exit 1
    fi

    # A plain "start" is a no-op when an instance is already up, which would
    # leave the OLD (pre-upgrade) binary running while we report success
    # (prestonbrown/helixscreen#1106). Restart so the new binary takes over.
    local action=start
    if pidof helix-screen >/dev/null 2>&1; then
        log_info "HelixScreen is already running -- restarting to load the new version..."
        action=restart
    fi

    if ! $SUDO "$INIT_SCRIPT_DEST" "$action"; then
        log_error "Failed to start HelixScreen."
        log_error "Check logs: launcher.log in /var/log/helixscreen, in the state dir's logs/ (for example /usr/data/helixscreen-state/logs), or in ${INSTALL_DIR}/logs"
        exit 1
    fi

    # Wait for service to start (may be slow on embedded hardware)
    local _
    for _ in 1 2 3 4 5; do
        sleep 1
        if $SUDO "$INIT_SCRIPT_DEST" status >/dev/null 2>&1; then
            # shellcheck disable=SC2034  # consumed by plan.sh (print_reboot_note)
            HELIX_UI_CONFIRMED=1
            log_success "HelixScreen is running!"
            return
        fi
    done
    log_warn "Service may still be starting..."
    log_warn "Check: $INIT_SCRIPT_DEST status"
}

# Deploy platform-specific hook file
# Copies the correct hook file to $INSTALL_DIR/platform/hooks.sh so the
# init script can source it at runtime.
deploy_platform_hooks() {
    local install_dir="$1"
    local platform="$2"  # "ad5m-forgex", "ad5m-kmod", "pi", "k1"
    # Tarball ships platform hooks under assets/config/ as part of the
    # read-only seed bundle (see scripts/package.sh). The lookup path must
    # match that layout exactly: a wrong one fails silently — no hooks file is
    # copied, platform_stop_competing_uis() stays a no-op, and the stock UI
    # keeps running alongside HelixScreen on every sysv platform.
    local hooks_src="${install_dir}/assets/config/platform/hooks-${platform}.sh"

    if [ ! -f "$hooks_src" ]; then
        log_warn "No platform hooks for: $(platform_label "$platform")"
        return 0
    fi

    # Try without sudo first: during self-update INSTALL_DIR is pi-owned so no root
    # is needed.  Fall back to sudo for fresh installs where the directory may be
    # root-owned or not yet created.  Under NoNewPrivileges sudo is blocked, so
    # the sudo fallbacks must be silent and non-fatal.
    mkdir -p "${install_dir}/platform" 2>/dev/null || $SUDO mkdir -p "${install_dir}/platform" 2>/dev/null || true
    cp "$hooks_src" "${install_dir}/platform/hooks.sh" 2>/dev/null || $SUDO cp "$hooks_src" "${install_dir}/platform/hooks.sh" 2>/dev/null || true
    chmod +x "${install_dir}/platform/hooks.sh" 2>/dev/null || $SUDO chmod +x "${install_dir}/platform/hooks.sh" 2>/dev/null || true

    # Record the key so refresh-service-units.sh can re-deploy the hooks after
    # a Moonraker web update removes platform/. Written to the install dir and
    # relocated into printer_data with the other user config files.
    if [ -d "${install_dir}/config" ]; then
        printf '%s\n' "$platform" | $(file_sudo "${install_dir}/config") tee "${install_dir}/config/.platform_hook" >/dev/null 2>&1 || true
    fi

    # Every copy above is non-fatal, so success has to be observed rather than
    # assumed. A missing hooks.sh leaves each platform_* function the no-op stub
    # the init script declares, and nothing else reports that.
    if [ -s "${install_dir}/platform/hooks.sh" ]; then
        log_info "Deployed platform hooks: $(platform_label "$platform")"
    else
        log_warn "Platform hooks NOT deployed: ${install_dir}/platform/hooks.sh is missing or empty"
    fi
}

# Run an ownership command without ever failing the install. Tries without sudo
# first: during self-update under NoNewPrivileges sudo is blocked, but the files
# are already user-owned so the bare command succeeds. Falls back to sudo for
# fresh installs where root owns them.
_run_ownership_cmd() {
    "$@" 2>/dev/null || $SUDO "$@" 2>/dev/null || true
}

# Fix ownership of install directory for non-root service users.
# The entire INSTALL_DIR must be user-owned so that in-app self-updates
# (which run under NoNewPrivileges=true, blocking sudo) can replace
# files without root access.  ProtectSystem=strict in the service file
# limits filesystem writes to ReadWritePaths regardless of ownership.
# Uses -h to avoid following symlinks outside INSTALL_DIR.
fix_install_ownership() {
    local user="${KLIPPER_USER:-}"
    local group="${KLIPPER_GROUP:-$user}"

    [ -n "$user" ] || return 0
    [ -d "$INSTALL_DIR" ] || return 0

    # Root-run platforms (ad5m/ad5x/k1/k2/cc1/u1) need normalising too.  Root's
    # tar extract restores the uid/gid baked into the release archive, so the
    # tree ends up owned by the build machine's numeric ids, which need not
    # exist in the device's /etc/passwd.  The extract passes -o so a fresh
    # install lands as root; this re-chowns the whole tree regardless.
    log_info "Setting ownership to ${user}:${group}..."

    _run_ownership_cmd chown -Rh "${user}:${group}" "$INSTALL_DIR"
}

# Hand printer_data/config/helixscreen/ to the service user; the rule lives in
# the payload's fix-user-config-owner.sh. Call after the last step that writes
# into that directory.
fix_user_config_ownership() {
    local script="${INSTALL_DIR}/config/fix-user-config-owner.sh"
    [ -f "$script" ] || return 0
    _run_ownership_cmd sh "$script" "${KLIPPER_USER:-}" "${KLIPPER_GROUP:-${KLIPPER_USER:-}}" "$(helix_pd_helix_dir)"
}

# Stop service for update
stop_service() {
    local platform=${1:-}

    if [ "$platform" = "snapmaker-u1" ]; then
        stop_service_snapmaker_u1
        return
    fi

    if [ "$INIT_SYSTEM" = "systemd" ]; then
        # Under NoNewPrivileges (self-update), sudo is blocked.  The service will be
        # restarted by the watchdog after exit(0) — stopping it here isn't needed.
        if _has_no_new_privs; then
            log_info "Skipping service stop (NoNewPrivileges; restart via watchdog)"
        elif systemctl is-active --quiet "$SERVICE_NAME" 2>/dev/null; then
            log_info "Stopping existing HelixScreen service (systemd)..."
            run_logged $SUDO systemctl stop "$SERVICE_NAME" || true
        fi
    else
        # During in-app self-update, the app must stay running so the user sees
        # the update progress screen.  The watchdog restarts via _exit(0) after
        # install.sh exits — killing the process here would black-screen the display.
        if _is_self_update; then
            log_info "Skipping service stop (self-update; restart via watchdog)"
        else
            # Whether a UI was up decides whether a payload install starts
            # one again (mod_payload_restarts_ui).
            if pidof helix-screen >/dev/null 2>&1; then
                HELIX_UI_WAS_RUNNING=1
            fi
            # Try the configured init script location first
            if [ -n "$INIT_SCRIPT_DEST" ] && [ -x "$INIT_SCRIPT_DEST" ]; then
                log_info "Stopping existing HelixScreen service (SysV)..."
                $SUDO "$INIT_SCRIPT_DEST" stop 2>/dev/null || true
            fi
            # Also check all possible locations (for updates/uninstalls)
            for init_script in $HELIX_INIT_SCRIPTS; do
                if [ -x "$init_script" ]; then
                    log_info "Stopping HelixScreen at $init_script..."
                    $SUDO "$init_script" stop 2>/dev/null || true
                fi
            done
            # Also try to kill by name (watchdog first to prevent crash dialog flash)
            # shellcheck disable=SC2086
            kill_process_by_name $HELIX_PROCESSES || true
        fi
    fi
}

# Stop service (Snapmaker U1)
stop_service_snapmaker_u1() {
    if _is_self_update; then
        log_info "Skipping service stop (self-update; restart via watchdog)"
        return
    fi

    local init_src="${INSTALL_DIR}/config/helixscreen.init"
    if [ -x "$init_src" ]; then
        log_info "Stopping existing HelixScreen service (Snapmaker U1)..."
        $SUDO "$init_src" stop 2>/dev/null || true
    fi
    # Also kill by name in case init script stop didn't clean up
    # shellcheck disable=SC2086
    kill_process_by_name $HELIX_PROCESSES || true
}
