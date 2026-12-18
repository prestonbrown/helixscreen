# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The one ssh call to the thelio gate (#1910), sourced by lab-farm-nightly.sh and
# claim-via-gate.sh. The gate's host key must already be known: BatchMode never asks, and
# StrictHostKeyChecking=yes refuses a key it does not know. LAB_NIGHTLY_GATE names the
# destination, LAB_NIGHTLY_GATE_KEY the key (default ~/.ssh/helix-lab-gate) and
# LAB_NIGHTLY_GATE_KNOWN_HOSTS a file holding the gate's host key (default ssh's own).

# lab_gate_ssh <command words...>: the gate's answer, its exit status (126 for a refusal).
lab_gate_ssh() {
    local opts=(-i "${LAB_NIGHTLY_GATE_KEY:-$HOME/.ssh/helix-lab-gate}" -o BatchMode=yes
        -o ConnectTimeout=15 -o IdentitiesOnly=yes -o StrictHostKeyChecking=yes)
    [ -n "${LAB_NIGHTLY_GATE_KNOWN_HOSTS:-}" ] &&
        opts+=(-o "UserKnownHostsFile=$LAB_NIGHTLY_GATE_KNOWN_HOSTS")
    ssh "${opts[@]}" "$LAB_NIGHTLY_GATE" "$@"
}

# lab_gate_host_known: 0 when the gate's host key is in the known-hosts file ssh will read,
# under the name ssh looks it up by: the host an ssh-config alias resolves to, and
# [host]:port for a port other than 22.
lab_gate_host_known() {
    local cfg host port name
    cfg=$(ssh -G "$LAB_NIGHTLY_GATE" 2>/dev/null) || return 1
    host=$(awk '$1 == "hostname" { print $2; exit }' <<<"$cfg")
    port=$(awk '$1 == "port" { print $2; exit }' <<<"$cfg")
    [ -n "$host" ] || return 1
    name=$host
    [ -z "$port" ] || [ "$port" = 22 ] || name="[$host]:$port"
    ssh-keygen -F "$name" -f "${LAB_NIGHTLY_GATE_KNOWN_HOSTS:-$HOME/.ssh/known_hosts}" >/dev/null 2>&1
}
