#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The default systemctl shadow in helpers.bash (the comment block on
# install_systemctl_shim states why it must be automatic, not opt-in).
# These pin its contract: shadowing lands on load, the shim is inert, a
# test's own mock still overrides it, and the escape hatch restores the
# host binary. The host systemctl itself is never executed here - each
# invocation is guarded by proving the shim is what resolves first.

@test "loading helpers shadows systemctl on PATH" {
    load helpers
    [ "$(type -P systemctl)" = "$BATS_TEST_TMPDIR/bin/systemctl" ] \
        || fail "systemctl resolves to $(type -P systemctl), not the shim"
}

@test "the default shim is inert: systemctl calls succeed without effect" {
    load helpers
    # Guard BEFORE invoking: if the shadow is broken, running systemctl here
    # would be the one place a test interrogates the host's polkit.
    [ "$(type -P systemctl)" = "$BATS_TEST_TMPDIR/bin/systemctl" ] \
        || fail "shim not on PATH; refusing to invoke the real systemctl"
    run systemctl stop helixscreen-update.path
    [ "$status" -eq 0 ]
    run systemctl disable helixscreen-update.path
    [ "$status" -eq 0 ]
    run systemctl daemon-reload
    [ "$status" -eq 0 ]
}

