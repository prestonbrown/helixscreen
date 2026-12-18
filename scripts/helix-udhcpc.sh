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
#    Where another interface without carrier still holds a default route, its
#    ignore_routes_with_linkdown is set, so the kernel stops choosing that dead
#    route (an equal metric would share flows between the two); its previous
#    value is restored at deconfig;
#  - the Wi-Fi nameservers go after the existing ones, and a search line is
#    added only when no other interface has written resolver lines.
#
# Every line it writes to resolv.conf ends in "# <interface>", like BusyBox's
# script, so deconfig removes exactly those. POSIX sh (BusyBox ash).
#
# udhcpc sets: interface ip subnet broadcast router dns domain search.
# HELIX_RESOLV_CONF, HELIX_SYS_NET, HELIX_IPV4_CONF and HELIX_UDHCPC_STATE_DIR
# override the resolver file, /sys/class/net, /proc/sys/net/ipv4/conf and the
# directory of this script's state (tests).
# shellcheck disable=SC2154 # udhcpc sets ip, dns and the rest in the environment

RESOLV_CONF="${HELIX_RESOLV_CONF:-/etc/resolv.conf}"
SYS_NET="${HELIX_SYS_NET:-/sys/class/net}"
IPV4_CONF="${HELIX_IPV4_CONF:-/proc/sys/net/ipv4/conf}"
STATE_DIR="${HELIX_UDHCPC_STATE_DIR:-/tmp}"
WIFI_METRIC=600

[ -n "$1" ] || { echo "helix-udhcpc: run by udhcpc with an event name" >&2; exit 1; }
[ -n "$interface" ] || exit 1
[ -e "$RESOLV_CONF" ] || : > "$RESOLV_CONF"

# The resolver file with our lines dropped and $1 (lines, may be empty) added.
# resolv.conf is often a symlink into /tmp: the new file is written beside the
# link's target and renamed over it, so a reader sees the old file or the new
# one, never an empty one, and the link stays. flock keeps two runs of this
# script apart where the applet exists.
replace_resolver() {
    target=$(readlink -f "$RESOLV_CONF" 2>/dev/null) || target=$RESOLV_CONF
    [ -n "$target" ] || target=$RESOLV_CONF
    tmp=$(mktemp "$(dirname "$target")/.helix-resolv.XXXXXX") || return 0
    grep -v -e "# $interface\$" "$target" > "$tmp"
    [ -n "$1" ] && printf '%s\n' "$1" >> "$tmp"
    chmod 644 "$tmp"
    mv -f "$tmp" "$target" || rm -f "$tmp"
}

RESOLV_LOCK="$STATE_DIR/helix-udhcpc.resolv.lock"

write_resolver() {
    if command -v flock > /dev/null 2>&1; then
        (
            flock 9
            replace_resolver "$1"
        ) 9> "$RESOLV_LOCK"
    else
        replace_resolver "$1"
    fi
}

# Remove the lock file, unless another run of this script holds it now.
remove_resolver_lock() {
    [ -e "$RESOLV_LOCK" ] || return 0
    if command -v flock > /dev/null 2>&1; then
        # shellcheck disable=SC2094 # fd 9 only holds the lock; nothing reads the file
        (flock -n 9 && rm -f "$RESOLV_LOCK") 9>> "$RESOLV_LOCK"
    else
        rm -f "$RESOLV_LOCK"
    fi
}

# The interfaces whose ignore_routes_with_linkdown this script set, with the
# value each had before, one "interface value" per line.
LINKDOWN_STATE="$STATE_DIR/helix-udhcpc.$interface.linkdown"

# Have the kernel skip default routes on interfaces that lost carrier.
ignore_dead_default_routes() {
    for ifc in $(default_routes | awk -v me="$interface" '$3 != me { print $3 }'); do
        [ "$(cat "$SYS_NET/$ifc/carrier" 2>/dev/null)" = 1 ] && continue
        knob="$IPV4_CONF/$ifc/ignore_routes_with_linkdown"
        old=$(cat "$knob" 2>/dev/null) || continue
        [ "$old" = 1 ] && continue
        grep -q "^$ifc " "$LINKDOWN_STATE" 2>/dev/null || echo "$ifc $old" >> "$LINKDOWN_STATE"
        echo 1 > "$knob"
    done
}

restore_linkdown_settings() {
    [ -f "$LINKDOWN_STATE" ] || return 0
    while read -r ifc old; do
        echo "$old" > "$IPV4_CONF/$ifc/ignore_routes_with_linkdown" 2>/dev/null
    done < "$LINKDOWN_STATE"
    rm -f "$LINKDOWN_STATE"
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
        restore_linkdown_settings
        remove_resolver_lock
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
            ignore_dead_default_routes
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
