#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The default systemctl shadow in helpers.bash; the comment block on install_systemctl_shim
# says why it is automatic.

@test "loading helpers puts an inert systemctl first on PATH" {
    load helpers
    # Check before invoking: with a broken shadow this would reach the host's polkit.
    [ "$(type -P systemctl)" = "$BATS_TEST_TMPDIR/bin/systemctl" ] \
        || fail "systemctl resolves to $(type -P systemctl), not the shim"
    local verb
    for verb in stop disable; do
        run systemctl "$verb" helixscreen-update.path
        [ "$status" -eq 0 ] || fail "$verb: $output"
    done
}
