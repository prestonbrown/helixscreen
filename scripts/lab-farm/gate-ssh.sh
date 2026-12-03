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

# lab_gate_host_known: 0 when the gate's host key is in the known-hosts file ssh will read.
lab_gate_host_known() {
    local host=${LAB_NIGHTLY_GATE#*@}
    ssh-keygen -F "$host" -f "${LAB_NIGHTLY_GATE_KNOWN_HOSTS:-$HOME/.ssh/known_hosts}" >/dev/null 2>&1
}
