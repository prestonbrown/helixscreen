#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# udhcpc event script for the DHCP client HelixScreen starts on a Wi-Fi join it
# made (src/network/wifi_dhcp_client.cpp passes it with -s). It configures the
# lease the way BusyBox's default script does, except that a wired link already
# set up keeps carrying traffic and name lookups:
#
#  - the Wi-Fi default route gets metric 0 only when no other interface with
#    carrier has a default route, otherwise a higher metric, so Ethernet stays
#    preferred. An unplugged cable keeps its route until its lease runs out, so
#    carrier, not the route, decides; the app sends a renew (SIGUSR1) when
#    another interface's carrier changes, and the renew re-ranks the route,
#    adding the new one before removing the old so there is always a default;
#  - the Wi-Fi nameservers go after the existing ones, and a search line is
#    added only when no other interface has written resolver lines.
#
# Every line it writes to resolv.conf ends in "# <interface>", like BusyBox's
# script, so deconfig removes exactly those. POSIX sh (BusyBox ash).
#
# udhcpc sets: interface ip subnet broadcast router dns domain search.
# HELIX_RESOLV_CONF and HELIX_SYS_NET override the resolver file and
# /sys/class/net (tests).
# shellcheck disable=SC2154 # udhcpc sets ip, dns and the rest in the environment

RESOLV_CONF="${HELIX_RESOLV_CONF:-/etc/resolv.conf}"
SYS_NET="${HELIX_SYS_NET:-/sys/class/net}"
WIFI_METRIC=600

[ -n "$1" ] || { echo "helix-udhcpc: run by udhcpc with an event name" >&2; exit 1; }
[ -n "$interface" ] || exit 1
[ -e "$RESOLV_CONF" ] || : > "$RESOLV_CONF"

# The resolver file with our lines dropped and $1 (lines, may be empty) added,
# written in one go: resolv.conf is often a symlink into /tmp, so it is
# rewritten in place, and another writer must not see it half done. flock
# keeps two runs of this script apart where the applet exists.
write_resolver() {
    tmp=$(mktemp) || return 0
    grep -v -e "# $interface\$" "$RESOLV_CONF" > "$tmp"
    [ -n "$1" ] && printf '%s\n' "$1" >> "$tmp"
    if command -v flock > /dev/null 2>&1; then
        (
            flock 9
            cat "$tmp" > "$RESOLV_CONF"
        ) 9> "${TMPDIR:-/tmp}/helix-udhcpc.resolv.lock"
    else
        cat "$tmp" > "$RESOLV_CONF"
    fi
    rm -f "$tmp"
}

# Default routes as "gateway metric interface", one per line.
default_routes() {
    route -n 2>/dev/null | awk '$1 == "0.0.0.0" && $3 == "0.0.0.0" { print $2, $5, $NF }'
}

# Remove our default routes, except the "gateway metric" lines listed in $1.
drop_our_default_routes() {
    default_routes | while read -r gw metric ifc; do
        [ "$ifc" = "$interface" ] || continue
        printf '%s\n' "$1" | grep -q -F -x "$gw $metric" && continue
        route del default gw "$gw" dev "$interface" metric "$metric"
    done
}

# True when another interface that has carrier holds a default route.
other_default_route() {
    for ifc in $(default_routes | awk -v me="$interface" '$3 != me { print $3 }'); do
        [ "$(cat "$SYS_NET/$ifc/carrier" 2>/dev/null)" = 1 ] && return 0
    done
    return 1
}

# Our default route through each of $router, the first at metric $1 and each
# next one a metric higher, as BusyBox's script ranks them. The new routes go in
# before the old ones come out, and the old ones stay when an add fails, so the
# host is never left without a default route.
set_default_routes() {
    metric=$1
    wanted=""
    added=1
    for gw in $router; do
        wanted="$wanted$gw $metric
"
        if ! default_routes | grep -q -F -x "$gw $metric $interface"; then
            route add default gw "$gw" dev "$interface" metric "$metric" || added=0
        fi
        metric=$((metric + 1))
    done
    [ "$added" = 1 ] && drop_our_default_routes "$wanted"
}

case "$1" in
    deconfig)
        ifconfig "$interface" up
        ifconfig "$interface" 0.0.0.0
        drop_our_default_routes ""
        write_resolver ""
        ;;

    leasefail|nak)
        drop_our_default_routes ""
        write_resolver ""
        ;;

    bound|renew)
        ifconfig "$interface" "$ip" ${broadcast:+broadcast "$broadcast"} \
            ${subnet:+netmask "$subnet"}

        if [ -n "$router" ]; then
            metric=0
            other_default_route && metric=$WIFI_METRIC
            set_default_routes "$metric"
        fi

        lines=""
        search_list="${search:-$domain}"
        if [ -n "$search_list" ] && ! grep -v -e "# $interface\$" "$RESOLV_CONF" |
            grep -q -E '^[[:space:]]*(nameserver|search|domain)[[:space:]]'; then
            lines="search $search_list # $interface"
        fi
        for server in $dns; do
            lines="${lines:+$lines
}nameserver $server # $interface"
        done
        write_resolver "$lines"
        ;;
esac

exit 0
