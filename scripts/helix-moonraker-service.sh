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
# restarts moonraker.service through systemctl, which ensure-polkit-rule.sh
# allows the HelixScreen user. Anything else has no known way.
#
# HELIX_HOOKS_FILE, HELIX_SYSTEMD_RUN_DIR and HELIX_SYSTEMCTL override the hook
# file, /run/systemd/system and systemctl for tests.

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

if [ -f "$hooks" ]; then
    # shellcheck disable=SC1090  # the installed platform hook
    . "$hooks"
fi

# An init script named by the platform hook.
if command -v platform_moonraker_init_script >/dev/null 2>&1; then
    init_script=$(platform_moonraker_init_script)
    if [ -z "$init_script" ] || [ ! -x "$init_script" ]; then
        echo "helix-moonraker-service: no Moonraker init script at '${init_script}'" >&2
        exit "$HELIX_EXIT_UNSUPPORTED"
    fi
    [ "$verb" = check ] && exit 0
    echo "helix-moonraker-service: $init_script restart" >&2
    exec "$init_script" restart
fi

# systemd: the marker sd_booted() reads, then the unit itself.
if [ -d "$systemd_run_dir" ] && command -v "$systemctl_bin" >/dev/null 2>&1 &&
    "$systemctl_bin" cat moonraker.service >/dev/null 2>&1; then
    [ "$verb" = check ] && exit 0
    echo "helix-moonraker-service: systemctl restart moonraker.service" >&2
    exec "$systemctl_bin" --no-ask-password restart moonraker.service
fi

echo "helix-moonraker-service: no known way to restart Moonraker on this host" >&2
exit "$HELIX_EXIT_UNSUPPORTED"
