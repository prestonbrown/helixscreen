#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
HOOKS_DIR="$WORKTREE_ROOT/assets/config/platform"
CACHE_DIR_CPP="$WORKTREE_ROOT/src/settings/helix_cache_dir.cpp"

setup() {
    load helpers
}

# The value a hook exports for HELIX_CACHE_DIR, or empty when it sets none.
hook_cache_dir() {
    sed -n 's/.*export HELIX_CACHE_DIR="\([^"]*\)".*/\1/p' "$HOOKS_DIR/hooks-$1.sh" \
        | sed -E 's/^\$\{HELIX_CACHE_DIR:-(.*)\}$/\1/'
}

# CC1 has no /opt and only /user-resource is writable bulk storage; the AD5X log
# stays where the mod's archiver looks; pi and m1 use the discovered install root.
@test "each platform hook puts its cache and log where that device can hold them" {
    local platform cache log got
    while IFS='|' read -r platform cache log; do
        got=$(hook_cache_dir "$platform") || { echo "row: $platform: no hooks file"; return 1; }
        [ "$got" = "$cache" ] || { echo "row: $platform: cache '$got'"; return 1; }
        [ -z "$log" ] || grep -qF "HELIX_LOG_FILE=\"\${HELIX_LOG_FILE:-$log}\"" "$HOOKS_DIR/hooks-$platform.sh" ||
            { echo "row: $platform: log not at $log"; return 1; }
    done <<'ROWS'
cc1|/user-resource/helixscreen-state/cache|/user-resource/helixscreen-state/logs/helix.log
k1|/usr/data/helixscreen-state/cache|/usr/data/helixscreen-state/logs/helix.log
k2|/mnt/UDISK/helixscreen-state/cache|/mnt/UDISK/helixscreen-state/logs/helix.log
ad5x|/srv/helixscreen-state/cache|/opt/config/mod_data/log/helix.log
m1||
pi||
ROWS
}

@test "cc1 compile-time rung agrees with its hook" {
    # The hook wins at runtime, but the compile-time rung is what a build with
    # no hooks deployed falls back to, so a disagreement here is a second copy
    # of the same fact drifting on its own.
    local from_hook
    from_hook="$(hook_cache_dir cc1)"
    # The rung is the state root; board_cache_candidates() appends /cache/<subdir>.
    local root="${from_hook%/cache}"
    run grep -A8 'case board::Board::Cc1:' "$CACHE_DIR_CPP"
    [ "$status" -eq 0 ] || fail "no CC1 rung in helix_cache_dir.cpp"
    contains "$root" "$output"
}

CONSUMERS="src/diagnostics/log_collector.cpp src/diagnostics/debug_bundle_collector_crash.cpp src/update/update_checker_install.cpp"

@test "no hook puts cache or logs inside that platform's install root" {
    # The roots each hook's platform installs to, from set_install_paths.
    declare -A ROOT=(
        [k1]=/usr/data/helixscreen
        [k2]=/mnt/UDISK/helixscreen
        [cc1]=/user-resource/helixscreen
        [ad5x]=/srv/helixscreen
        [snapmaker-u1]=/userdata/helixscreen
    )
    local failures=""
    for plat in "${!ROOT[@]}"; do
        local f="$HOOKS_DIR/hooks-$plat.sh"
        [ -f "$f" ] || continue
        local root="${ROOT[$plat]}"
        while read -r path; do
            [ -n "$path" ] || continue
            case "$path" in
                "$root"/*|"$root") failures="$failures $plat:$path" ;;
            esac
        done <<< "$(sed -n 's/.*export HELIX_\(CACHE_DIR\|LOG_FILE\)="\([^"]*\)".*/\2/p' "$f")"
    done
    [ -z "$failures" ] || fail "state inside the payload, which updates delete:$failures"
}

@test "a log tail can still find the moved logs" {
    # Moving the logs without teaching the search is how a debug bundle ends up
    # with the field silently absent.
    for d in /usr/data/helixscreen-state /user-resource/helixscreen-state \
             /userdata/helixscreen-state /srv/helixscreen-state; do
        run grep -c -- "\"$d\"" "$WORKTREE_ROOT/include/helix_install_roots.h"
        [ "$output" != "0" ] || fail "$d is not in kStateRoots; its logs are unreachable"
    done
}

@test "uninstall sweeps the state dirs and the legacy in-payload ones" {
    run bash -c "export SUDO=''; . '$WORKTREE_ROOT/scripts/lib/installer/common.sh'; helix_state_sweep_paths"
    [ "$status" -eq 0 ] || fail "helix_state_sweep_paths failed: $output"
    contains "/usr/data/helixscreen-state/cache" "$output"
    contains "/usr/data/helixscreen-state/logs" "$output"
    # The legacy location an older install still has must stay swept, or an
    # upgrade-then-uninstall leaves it behind.
    contains "/usr/data/helixscreen/cache" "$output"
    contains "/user-resource/helixscreen/cache" "$output"
}
