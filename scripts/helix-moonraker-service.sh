#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# helix-moonraker-service.sh: restart this host's Moonraker service.
#
# Shipped as <install root>/bin/helix-moonraker-service.sh and run by
# helix-screen (src/platform/moonraker_service.cpp) when Moonraker on this host
# is not running. The app passes one fixed verb and nothing else:
#
#   check    exit 0 when this host has a known way to restart Moonraker
#   restart  restart it; exit 0 once the service manager accepted the restart
#
# Exit 3 means no known way on this host; any other non-zero is a failure, with
# the reason on stderr.
#
# Which service manager runs Moonraker is platform knowledge, and it lives in
# the platform hook (<install root>/platform/hooks.sh): a hook for a printer
# whose init script starts Moonraker defines platform_moonraker_init_script,
# which prints that script's fixed path. Without one, a host running systemd
# restarts moonraker.service through systemctl. Anything else has no known way.
#
# A way this user cannot use is no way: `check` answers 3 for it, so the app
# never offers a restart that fails. An init script needs root (PAXX runs the
# U1's HelixScreen as `gui`). systemctl needs root, the rule
# ensure-polkit-rule.sh writes for this user, or polkit's yes to managing
# units at all (systemd_restart_allowed); the service runs with
# NoNewPrivileges, so sudo is never an answer. Only the unit moonraker.service
# is known: a multi-instance host (KIAUH's moonraker-1.service) has no known
# way.
#
# HELIX_HOOKS_FILE, HELIX_SYSTEMD_RUN_DIR, HELIX_SYSTEMCTL, HELIX_PKCHECK,
# HELIX_POLKIT_RULE, HELIX_EUID and HELIX_USER_NAME override the hook file,
# /run/systemd/system, systemctl, pkcheck, the polkit rule file, `id -u` and
# `id -un` for tests.

HELIX_EXIT_UNSUPPORTED=3

verb="${1:-}"
case "$verb" in
    check | restart) ;;
    *)
        echo "usage: $0 check|restart" >&2
        exit 2
        ;;
esac

script_dir=$(cd "$(dirname "$0")" 2>/dev/null && pwd)
hooks="${HELIX_HOOKS_FILE:-${script_dir%/bin}/platform/hooks.sh}"
systemd_run_dir="${HELIX_SYSTEMD_RUN_DIR:-/run/systemd/system}"
systemctl_bin="${HELIX_SYSTEMCTL:-systemctl}"
pkcheck_bin="${HELIX_PKCHECK:-pkcheck}"
polkit_rule="${HELIX_POLKIT_RULE:-/etc/polkit-1/rules.d/49-helixscreen-moonraker.rules}"
euid="${HELIX_EUID:-$(id -u)}"
user_name="${HELIX_USER_NAME:-$(id -un 2>/dev/null)}"

# unusable <reason>: no known way for this user; exits 3.
unusable() {
    echo "helix-moonraker-service: $1" >&2
    exit "$HELIX_EXIT_UNSUPPORTED"
}

# True when this user may restart moonraker.service through systemd: root;
# the rule ensure-polkit-rule.sh writes, naming this user; or a polkit grant
# of manage-units over every unit (Moonraker's own rule for its user). That
# last question goes to pkcheck without --detail: polkit 0.113 and later
# refuse details from a caller that is not uid 0 or the action's owner ("Only
# trusted callers ... can use CheckAuthorization() and pass details"), so a
# question about this one unit cannot be asked from here, and our rule, which
# names the unit, answers no to the broad one.
systemd_restart_allowed() {
    [ "$euid" = 0 ] && return 0
    if [ -f "$polkit_rule" ] &&
        grep -qF "subject.user === \"$user_name\"" "$polkit_rule" 2>/dev/null; then
        return 0
    fi
    command -v "$pkcheck_bin" >/dev/null 2>&1 || return 1
    "$pkcheck_bin" --action-id org.freedesktop.systemd1.manage-units --process $$ >/dev/null 2>&1
}

if [ -f "$hooks" ]; then
    # shellcheck disable=SC1090  # the installed platform hook
    . "$hooks"
fi

# An init script named by the platform hook.
if command -v platform_moonraker_init_script >/dev/null 2>&1; then
    init_script=$(platform_moonraker_init_script)
    if [ -z "$init_script" ] || [ ! -x "$init_script" ]; then
        unusable "no Moonraker init script at '${init_script}'"
    fi
    [ "$euid" = 0 ] || unusable "$init_script needs root; this runs as uid $euid"
    [ "$verb" = check ] && exit 0
    echo "helix-moonraker-service: $init_script restart" >&2
    exec "$init_script" restart
fi

# systemd: the marker sd_booted() reads, then the unit itself.
if [ -d "$systemd_run_dir" ] && command -v "$systemctl_bin" >/dev/null 2>&1 &&
    "$systemctl_bin" cat moonraker.service >/dev/null 2>&1; then
    systemd_restart_allowed || unusable "polkit does not let uid $euid restart moonraker.service"
    [ "$verb" = check ] && exit 0
    echo "helix-moonraker-service: systemctl restart moonraker.service" >&2
    exec "$systemctl_bin" --no-ask-password restart moonraker.service
fi

unusable "no known way to restart Moonraker on this host"
