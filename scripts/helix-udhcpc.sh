#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# udhcpc event script for the DHCP client HelixScreen starts on a Wi-Fi join it
# made (src/network/wifi_dhcp_client.cpp passes it with -s). It configures the
# lease the way BusyBox's default script does, except that a wired link already
# set up keeps carrying traffic and name lookups:
#
#  - the Wi-Fi default route gets metric 0 only when no other interface has a
#    default route, otherwise a higher metric, so Ethernet stays preferred;
#  - the Wi-Fi nameservers go after the existing ones, and a search line is
#    added only when no other interface has written resolver lines.
#
# Every line it writes to resolv.conf ends in "# <interface>", like BusyBox's
# script, so deconfig removes exactly those. POSIX sh (BusyBox ash).
#
# udhcpc sets: interface ip subnet broadcast router dns domain search.
# HELIX_RESOLV_CONF overrides the resolver file (tests).
# shellcheck disable=SC2154 # udhcpc sets ip, dns and the rest in the environment

RESOLV_CONF="${HELIX_RESOLV_CONF:-/etc/resolv.conf}"
WIFI_METRIC=600

[ -n "$1" ] || { echo "helix-udhcpc: run by udhcpc with an event name" >&2; exit 1; }
[ -n "$interface" ] || exit 1
[ -e "$RESOLV_CONF" ] || : > "$RESOLV_CONF"

# Rewrite in place: resolv.conf is often a symlink into /tmp.
drop_our_resolver_lines() {
    tmp=$(mktemp) || return 0
    grep -v -e "# $interface\$" "$RESOLV_CONF" > "$tmp"
    cat "$tmp" > "$RESOLV_CONF"
    rm -f "$tmp"
}

drop_our_default_routes() {
    while route del default gw 0.0.0.0 dev "$interface" 2>/dev/null; do :; done
}

# True when an interface other than ours has a default route.
other_default_route() {
    route -n 2>/dev/null | awk -v ifc="$interface" '
        $1 == "0.0.0.0" && $3 == "0.0.0.0" && $NF != ifc { found = 1 }
        END { exit found ? 0 : 1 }'
}

case "$1" in
    deconfig)
        ifconfig "$interface" up
        ifconfig "$interface" 0.0.0.0
        drop_our_default_routes
        drop_our_resolver_lines
        ;;

    leasefail|nak)
        drop_our_default_routes
        drop_our_resolver_lines
        ;;

    bound|renew)
        ifconfig "$interface" "$ip" ${broadcast:+broadcast "$broadcast"} \
            ${subnet:+netmask "$subnet"}

        if [ -n "$router" ]; then
            drop_our_default_routes
            metric=0
            other_default_route && metric=$WIFI_METRIC
            for gw in $router; do
                route add default gw "$gw" dev "$interface" metric "$metric"
            done
        fi

        drop_our_resolver_lines
        search_list="${search:-$domain}"
        if [ -n "$search_list" ] &&
            ! grep -q -E '^[[:space:]]*(nameserver|search|domain)[[:space:]]' "$RESOLV_CONF"; then
            echo "search $search_list # $interface" >> "$RESOLV_CONF"
        fi
        for server in $dns; do
            echo "nameserver $server # $interface" >> "$RESOLV_CONF"
        done
        ;;
esac

exit 0
