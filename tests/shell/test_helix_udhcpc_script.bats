#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/helix-udhcpc.sh, the event script of the DHCP client the app starts on
# a Wi-Fi join. It runs here with ifconfig and route replaced by fakes on PATH:
# route keeps a small default-route table in a file and prints it the way
# `route -n` does, and the resolver file is a temp file. The cases: a wired
# default route present or absent at bound, the resolver lines it adds beside
# another interface's, and deconfig removing exactly what bound added.

setup() {
    load helpers
    SCRIPT="$BATS_TEST_DIRNAME/../../scripts/helix-udhcpc.sh"

    ROUTES="$BATS_TEST_TMPDIR/routes"
    IFCONFIG_LOG="$BATS_TEST_TMPDIR/ifconfig.log"
    : > "$ROUTES"
    : > "$IFCONFIG_LOG"
    export ROUTES IFCONFIG_LOG

    export HELIX_RESOLV_CONF="$BATS_TEST_TMPDIR/resolv.conf"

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
        echo "$4 $6 $8" >> "$ROUTES"
        ;;
    del)
        line=$(grep -n " $6 " "$ROUTES" | head -n 1 | cut -d: -f1)
        [ -n "$line" ] || exit 1
        sed -i "${line}d" "$ROUTES"
        ;;
esac'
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
    bound
    interface=wlan0 ip=192.168.50.20 subnet=255.255.255.0 router=192.168.50.1 \
        dns="192.168.50.1" sh "$SCRIPT" renew
    [ "$(cat "$ROUTES")" = "10.0.0.1 eth0 0
192.168.50.1 wlan0 600" ]
    [ "$(grep -c '# wlan0' "$HELIX_RESOLV_CONF")" -eq 1 ]
}

@test "deconfig removes exactly what bound added" {
    echo "10.0.0.1 eth0 0" > "$ROUTES"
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
