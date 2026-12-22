#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# An in-app update forks the installer from helix-screen, which raises its own
# oom_score_adj so the kernel kills it before Klipper. The installer drops a
# positive inherited score to 0 before starting services, so dropbear and the
# Creality backend are not early OOM victims (#2121).

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    unset _HELIX_COMMON_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh" 2>/dev/null || true
    OOM="$BATS_TEST_TMPDIR/oom_score_adj"
}

# Columns: the score found, the score left, what is logged.
@test "only an inherited positive oom score is reset to 0" {
    local before after says
    while IFS='|' read -r before after says; do
        echo "$before" > "$OOM"
        run reset_inherited_oom_score_adj "$OOM"
        [ "$status" -eq 0 ] && [ "$(cat "$OOM")" = "$after" ] && [[ "$output" == *"$says"* ]] &&
            { [ -n "$says" ] || [ -z "$output" ]; } || fail "$before: $(cat "$OOM") $output"
    done <<'EOF'
300|0|Reset inherited oom_score_adj 300 to 0
0|0|
-500|-500|
EOF
    run reset_inherited_oom_score_adj "$BATS_TEST_TMPDIR/absent"
    [ "$status" -eq 0 ] && [ -z "$output" ] || fail "missing file: $output"
}

@test "apply_install resets the score before anything else runs" {
    first=$(sed -n '/^apply_install() {/,/^}/p' "$WORKTREE_ROOT/scripts/lib/installer/main.sh" \
        | grep -v '^\s*#' | grep -v '^\s*local ' | grep -v '^\s*$' | sed -n '2p')
    [[ "$first" == *reset_inherited_oom_score_adj* ]]
}
