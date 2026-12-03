# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The device rows of config/perf_budgets.json and the ssh command each needs. Sourced by
# scripts/perf-farm-check.sh and scripts/lab-farm.sh, which both reach the same fleet.

# farm_budgets <file>: FARM_BUDGETS, the device file to read. When <name>.local.json sits
# beside it (an untracked overlay for rows that name private hosts), its devices are appended
# to the tracked ones in a temporary copy, which farm_budgets_cleanup removes.
FARM_BUDGETS_TMP=""
# shellcheck disable=SC2034  # FARM_BUDGETS is read by the sourcing script
farm_budgets() {
    local overlay="${1%.json}.local.json"
    FARM_BUDGETS="$1"
    [ -f "$overlay" ] || return 0
    FARM_BUDGETS_TMP=$(mktemp "${TMPDIR:-/tmp}/farm-budgets.XXXXXX") || return 1
    jq -s '.[0].devices += (.[1].devices // []) | .[0]' "$1" "$overlay" >"$FARM_BUDGETS_TMP" || return 1
    FARM_BUDGETS="$FARM_BUDGETS_TMP"
}
farm_budgets_cleanup() {
    [ -z "$FARM_BUDGETS_TMP" ] || rm -f "$FARM_BUDGETS_TMP"
}

# farm_ssh_opts <extra options>: FARM_SSH_OPTS, the options every device call carries,
# then the caller's extra words (such as -o ProxyJump=user@host).
farm_ssh_opts() {
    FARM_SSH_OPTS=(-o ConnectTimeout=15 -o StrictHostKeyChecking=no)
    # shellcheck disable=SC2206
    FARM_SSH_OPTS+=(${1:-})
}

# farm_sshpass <variable> <ssh args...>: ssh through sshpass with the password in the named
# variable. The password reaches sshpass in its environment only, never on a command line.
# A caller's FARM_PREFIX array (such as setsid -w) runs in front of sshpass.
farm_sshpass() {
    local var="$1"
    shift
    SSHPASS="${!var}" ${FARM_PREFIX[@]+"${FARM_PREFIX[@]}"} sshpass -e "$@"
}

# farm_device_ssh <budgets file> <row index>: FARM_SSH, the command that reaches the row's
# host. A row naming password_env uses sshpass with that variable when it is set; every
# other device, and a row whose variable is unset, uses keys.
# shellcheck disable=SC2034  # FARM_SSH is read by the sourcing script
farm_device_ssh() {
    local pass_env
    pass_env=$(jq -r ".devices[$2].password_env // \"\"" "$1")
    FARM_SSH=(ssh -o BatchMode=yes)
    if [[ -n "$pass_env" && -n "${!pass_env:-}" ]]; then
        FARM_SSH=(farm_sshpass "$pass_env" ssh -o PubkeyAuthentication=no)
    fi
}
