# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The ssh command for one device row of config/perf_budgets.json. Sourced by
# scripts/perf-farm-check.sh and scripts/lab-farm.sh, which both reach the same fleet.

# farm_ssh_opts <extra options>: FARM_SSH_OPTS, the options every device call carries,
# then the caller's extra words (such as -o ProxyJump=user@host).
farm_ssh_opts() {
    FARM_SSH_OPTS=(-o ConnectTimeout=15 -o StrictHostKeyChecking=no)
    # shellcheck disable=SC2206
    FARM_SSH_OPTS+=(${1:-})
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
        FARM_SSH=(env "SSHPASS=${!pass_env}" sshpass -e ssh -o PubkeyAuthentication=no)
    fi
}
