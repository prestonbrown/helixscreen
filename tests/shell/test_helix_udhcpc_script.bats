#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/helix-udhcpc.sh, the event script of the DHCP client the app starts on
# a Wi-Fi join. It runs here with ifconfig and route replaced by fakes on PATH:
# route keeps a small default-route table in a file and prints it the way
# `route -n` does, logging each add and del in order; the resolver file and
# /sys/class/net are temp files. The cases: a wired default route present or
# absent, with or without carrier, at bound and at a renew; the resolver lines
# it adds beside another interface's; deconfig removing exactly what bound added.

setup() {
    load helpers
    SCRIPT="$BATS_TEST_DIRNAME/../../scripts/helix-udhcpc.sh"

    ROUTES="$BATS_TEST_TMPDIR/routes"
    IFCONFIG_LOG="$BATS_TEST_TMPDIR/ifconfig.log"
    : > "$ROUTES"
    : > "$IFCONFIG_LOG"
    export ROUTES IFCONFIG_LOG

    export HELIX_RESOLV_CONF="$BATS_TEST_TMPDIR/resolv.conf"
    export HELIX_SYS_NET="$BATS_TEST_TMPDIR/sys-net"
    ROUTE_LOG="$BATS_TEST_TMPDIR/route.log"
    : > "$ROUTE_LOG"
    export ROUTE_LOG

    mock_command_script "ifconfig" 'echo "$*" >> "$IFCONFIG_LOG"'
    # route add default gw G dev I metric M | route del default gw 0.0.0.0 dev I | route -n
    mock_command_script "route" '
case "$1" in
    -n)
        echo "Kernel IP routing table"
        echo "Destination Gateway Genmask Flags Metric Ref Use Iface"
        while read -r gw ifc metric; do
            echo "0.0.0.0 $gw 0.0.0.0 UG $metric 0 0 $ifc"
        done < "$ROUTES"
        ;;
    add)
        echo "add $4 $6 $8" >> "$ROUTE_LOG"
        [ "$4" = "${UNREACHABLE_GW:-}" ] && exit 1
        echo "$4 $6 $8" >> "$ROUTES"
        ;;
    del)
        echo "del $4 $6 $8" >> "$ROUTE_LOG"
        line=$(grep -n -F -x "$4 $6 $8" "$ROUTES" | head -n 1 | cut -d: -f1)
        [ -n "$line" ] || exit 1
        sed -i "${line}d" "$ROUTES"
        ;;
esac'
}

carrier() { # carrier <interface> <0|1>
    mkdir -p "$HELIX_SYS_NET/$1"
    echo "$2" > "$HELIX_SYS_NET/$1/carrier"
}

bound() {
    interface=wlan0 ip=192.168.50.20 subnet=255.255.255.0 router=192.168.50.1 \
        dns="192.168.50.1 1.1.1.1" domain=wifi.lan sh "$SCRIPT" bound
}

@test "with no other default route, Wi-Fi takes metric 0 and writes the resolver" {
    run bound
    [ "$status" -eq 0 ]

    grep -q "wlan0 192.168.50.20 netmask 255.255.255.0" "$IFCONFIG_LOG"
    [ "$(cat "$ROUTES")" = "192.168.50.1 wlan0 0" ]
    [ "$(cat "$HELIX_RESOLV_CONF")" = "search wifi.lan # wlan0
nameserver 192.168.50.1 # wlan0
nameserver 1.1.1.1 # wlan0" ]
}

@test "with Ethernet's default route present, Wi-Fi's goes behind it and adds no search line" {
    echo "10.0.0.1 eth0 0" > "$ROUTES"
    carrier eth0 1
    printf 'search office.lan # eth0\nnameserver 10.0.0.1 # eth0\n' > "$HELIX_RESOLV_CONF"

    run bound
    [ "$status" -eq 0 ]

    [ "$(cat "$ROUTES")" = "10.0.0.1 eth0 0
192.168.50.1 wlan0 600" ]
    [ "$(cat "$HELIX_RESOLV_CONF")" = "search office.lan # eth0
nameserver 10.0.0.1 # eth0
nameserver 192.168.50.1 # wlan0
nameserver 1.1.1.1 # wlan0" ]
}

@test "an untagged resolver file also keeps its search line and comes first" {
    printf 'nameserver 10.0.0.1\n' > "$HELIX_RESOLV_CONF"
    run bound
    [ "$status" -eq 0 ]
    [ "$(cat "$HELIX_RESOLV_CONF")" = "nameserver 10.0.0.1
nameserver 192.168.50.1 # wlan0
nameserver 1.1.1.1 # wlan0" ]
}

@test "renew replaces its own lines and route rather than adding more" {
    echo "10.0.0.1 eth0 0" > "$ROUTES"
    carrier eth0 1
    bound
    interface=wlan0 ip=192.168.50.20 subnet=255.255.255.0 router=192.168.50.1 \
        dns="192.168.50.1" sh "$SCRIPT" renew
    [ "$(cat "$ROUTES")" = "10.0.0.1 eth0 0
192.168.50.1 wlan0 600" ]
    [ "$(grep -c '# wlan0' "$HELIX_RESOLV_CONF")" -eq 1 ]
}

@test "deconfig removes exactly what bound added" {
    echo "10.0.0.1 eth0 0" > "$ROUTES"
    carrier eth0 1
    printf 'search office.lan # eth0\nnameserver 10.0.0.1 # eth0\n' > "$HELIX_RESOLV_CONF"
    cp "$HELIX_RESOLV_CONF" "$BATS_TEST_TMPDIR/before"
    bound
    run grep -c '# wlan0' "$HELIX_RESOLV_CONF"
    [ "$output" -eq 2 ]

    interface=wlan0 run sh "$SCRIPT" deconfig
    [ "$status" -eq 0 ]
    [ "$(cat "$ROUTES")" = "10.0.0.1 eth0 0" ]
    cmp "$HELIX_RESOLV_CONF" "$BATS_TEST_TMPDIR/before"
    grep -q "wlan0 0.0.0.0" "$IFCONFIG_LOG"
}

@test "the resolver file is rewritten in place, so a symlink stays a symlink" {
    target="$BATS_TEST_TMPDIR/real-resolv.conf"
    : > "$target"
    ln -s "$target" "$HELIX_RESOLV_CONF"
    bound
    [ -L "$HELIX_RESOLV_CONF" ]
    grep -q "nameserver 1.1.1.1 # wlan0" "$target"
}

@test "an unplugged cable's leftover default route does not push Wi-Fi back" {
    echo "10.0.0.1 eth0 0" > "$ROUTES"
    carrier eth0 0
    run bound
    [ "$status" -eq 0 ]
    [ "$(cat "$ROUTES")" = "10.0.0.1 eth0 0
192.168.50.1 wlan0 0" ]
}

@test "a renew after the cable is pulled re-ranks Wi-Fi, adding the new route first" {
    echo "10.0.0.1 eth0 0" > "$ROUTES"
    carrier eth0 1
    bound
    [ "$(grep wlan0 "$ROUTES")" = "192.168.50.1 wlan0 600" ]

    carrier eth0 0
    : > "$ROUTE_LOG"
    interface=wlan0 ip=192.168.50.20 subnet=255.255.255.0 router=192.168.50.1 \
        dns="192.168.50.1" sh "$SCRIPT" renew
    [ "$(grep wlan0 "$ROUTES")" = "192.168.50.1 wlan0 0" ]
    [ "$(cat "$ROUTE_LOG")" = "add 192.168.50.1 wlan0 0
del 192.168.50.1 wlan0 600" ]

    carrier eth0 1
    : > "$ROUTE_LOG"
    interface=wlan0 ip=192.168.50.20 subnet=255.255.255.0 router=192.168.50.1 \
        dns="192.168.50.1" sh "$SCRIPT" renew
    [ "$(grep wlan0 "$ROUTES")" = "192.168.50.1 wlan0 600" ]
    [ "$(cat "$ROUTE_LOG")" = "add 192.168.50.1 wlan0 600
del 192.168.50.1 wlan0 0" ]
}

@test "a route that cannot be added leaves the old one in place" {
    echo "10.0.0.1 eth0 0" > "$ROUTES"
    carrier eth0 1
    bound
    carrier eth0 0
    UNREACHABLE_GW=192.168.50.1 interface=wlan0 ip=192.168.50.20 subnet=255.255.255.0 \
        router=192.168.50.1 dns="" sh "$SCRIPT" renew
    [ "$(grep wlan0 "$ROUTES")" = "192.168.50.1 wlan0 600" ]
}

@test "several routers are ranked one metric apart" {
    interface=wlan0 ip=192.168.50.20 subnet=255.255.255.0 \
        router="192.168.50.1 192.168.50.2" dns="" sh "$SCRIPT" bound
    [ "$(cat "$ROUTES")" = "192.168.50.1 wlan0 0
192.168.50.2 wlan0 1" ]
}
