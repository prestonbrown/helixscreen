#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# k1-creality-services.sh: turn the servers Creality Print and the Creality Cloud
# app talk to on or off, now and at every boot, and save the choice.
#
# Shipped as <install root>/scripts/k1-creality-services.sh beside the installer
# modules it uses, and run as root by helix-screen (src/settings/maker_settings.cpp).
# The app passes one fixed word and nothing else:
#
#   on    exit 0 once a server is running and the boot script is enabled
#   off   exit 0 once every server is stopped and the boot script is disabled
#
# Exit 3 means the servers followed but the choice could not be saved, so it may
# not last. Any other exit is a failure, with the reason on stderr. The work itself
# is apply_k1_creality_backend, the function the installer and every update call.

case "${1:-}" in
    on) choice=1 ;;
    off) choice=0 ;;
    *)
        echo "usage: $0 on|off" >&2
        exit 2
        ;;
esac

# The stock directories first, so pidof and kill are the system's own.
export PATH="/usr/sbin:/usr/bin:/sbin:/bin:${PATH:-}"
umask 022
here=$(cd "$(dirname "$0")" && pwd) || exit 1
# shellcheck disable=SC2034  # read by the modules
INSTALL_DIR=$(dirname "$here")
# shellcheck disable=SC2034  # read by the modules; the K1 runs HelixScreen as root
SUDO=""

# shellcheck source=scripts/lib/installer/common.sh
. "$here/common.sh" || exit 1
# shellcheck source=scripts/lib/installer/competing_uis.sh
. "$here/competing_uis.sh" || exit 1

# shellcheck source=scripts/lib/installer/platform.sh
. "$here/platform.sh" || exit 1

# detect_k1_firmware tells one K1 firmware from another and calls any other printer
# stock, so the platform is asked first. apply_k1_creality_backend refuses the rest.
if [ "$(detect_platform)" = k1 ]; then
    # shellcheck disable=SC2034  # read by competing_uis.sh
    K1_FIRMWARE=$(detect_k1_firmware)
fi

# The servers must not inherit helix-screen's raised OOM score.
reset_inherited_oom_score_adj

any_server_running() {
    for server in master-server app-server web-server; do
        pidof "$server" >/dev/null 2>&1 && return 0
    done
    return 1
}

applied=0
apply_k1_creality_backend "$choice" save || applied=1

# The servers are where they should be: was that all?
finish() {
    [ "$applied" = 0 ] && exit 0
    [ "$(_k1_backend_saved_choice)" = "$choice" ] || exit 3
    exit 1
}

if [ "$choice" = 0 ]; then
    if any_server_running || [ -x "$K1_CREALITY_BACKEND_INIT" ]; then
        echo "the servers are still on" >&2
        exit 1
    fi
    finish
fi

# The boot script starts them in the background: one that dies at once must not
# count, so look after a second, and give a slow start a few more.
for _ in 1 2 3 4 5; do
    sleep 1
    if any_server_running && [ -x "$K1_CREALITY_BACKEND_INIT" ]; then
        finish
    fi
done
echo "no server is running" >&2
exit 1
