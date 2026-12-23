#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The installer's scratch dir must be removed even when the run does not reach
# its success path.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
MAIN_SH="$WORKTREE_ROOT/scripts/lib/installer/main.sh"

setup() {
    load helpers
}

# A signal trap that only cleans up hands control back to the script, which
# then carries on with its download deleted. Each signal must end the run.
@test "a HUP, INT or TERM stops the installer: nothing after the signal runs" {
    command -v dash >/dev/null 2>&1 || skip "dash not installed"
    local traps sig code
    traps=$(grep -E "^trap '" "$MAIN_SH")

    for sig in HUP:129 INT:130 TERM:143; do
        code="${sig#*:}"
        sig="${sig%%:*}"
        run dash -c "cleanup_on_success() { echo CLEANUP; }
step_fail() { :; }
installer_exit_report() { :; }
$traps
kill -$sig \$\$
echo AFTER"
        [ "$status" -eq "$code" ] || fail "$sig exited $status, wanted $code"
        contains CLEANUP "$output" || fail "$sig skipped cleanup"
        lacks AFTER "$output" || fail "$sig let the installer continue"
    done
}

# The uninstall path's EXIT trap replaces main.sh's, so it has to sweep its
# sentinel and still remove the scratch dir, through the destructive-path guard.
@test "the uninstaller's EXIT trap removes only a recognizable scratch dir" {
    command -v dash >/dev/null 2>&1 || skip "dash not installed"
    local trap_line name want dir
    trap_line=$(grep -E "^[[:space:]]*trap '.*_sweep_uninstalling_sentinel.*' EXIT\$" \
        "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh")
    while read -r name want; do
        dir="$BATS_TEST_TMPDIR/$name"
        mkdir -p "$dir"
        echo payload > "$dir/helixscreen.zip"
        rm -f "$BATS_TEST_TMPDIR/swept"
        run dash -c ". \"\$1\"
TMP_DIR=\"\$2\"
SWEPT=\"\$3\"
_sweep_uninstalling_sentinel() { : > \"\$SWEPT\"; }
installer_exit_report() { :; }
$trap_line
exit 1" _ "$WORKTREE_ROOT/scripts/lib/installer/common.sh" "$dir" "$BATS_TEST_TMPDIR/swept"
        [ "$status" -eq 1 ] || fail "$name: exit $status: $output"
        [ -f "$BATS_TEST_TMPDIR/swept" ] || fail "$name: sentinel not swept"
        if [ "$want" = gone ]; then [ ! -e "$dir" ]; else [ -d "$dir" ]; fi || fail "$name: not $want: $output"
    done <<'EOF'
helixscreen-install gone
userdata kept
EOF
}
