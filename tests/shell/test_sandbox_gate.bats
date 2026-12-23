#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Proves the host sandbox in setup_suite.bash is active and catches an escape
# across each boundary a test can cross.

bats_require_minimum_version 1.5.0

SANDBOX_COMMANDS_DOC="killall pkill pidof reboot shutdown halt poweroff telinit launchctl crontab mount umount diskutil mkfs addr2line systemctl jobpool"

setup() {
    load helpers
    PRIVATE_LEDGER="$BATS_TEST_TMPDIR/ledger.tsv"
    : > "$PRIVATE_LEDGER"
}

# Run a deliberate escape without touching the suite ledger.
escape() {
    HELIX_TEST_SANDBOX_LEDGER="$PRIVATE_LEDGER" "$@"
}

@test "sandbox: the suite installed a ledger and a shim on PATH for every documented command" {
    [ -n "$HELIX_TEST_SANDBOX_LEDGER" ]
    [[ ":$PATH:" == *":$HELIX_TEST_SANDBOX_BIN:"* ]] || fail "sandbox bin is not on PATH: $PATH"
    local cmd
    for cmd in $SANDBOX_COMMANDS_DOC; do
        [ -x "$HELIX_TEST_SANDBOX_BIN/$cmd" ] || fail "no shim for $cmd"
    done
}

@test "sandbox: a make in the tree under test is blocked and recorded" {
    # REAL_TREE_MAKE_OK: deliberate escapes, each recorded in a private ledger
    # Started from outside the tree, so only the directory make is given counts.
    cd "$BATS_TEST_TMPDIR" || return 1
    local root="$HELIX_TEST_REPO_ROOT" n=0 shape
    run escape bash -c 'cd "$1" && make -n help' _ "$root"
    [ "$status" -ne 0 ]
    contains "blocked make in the tree under test" "$output"
    n=1
    for shape in "-C $root" "-C$root" "--directory=$root/mk" "--directory $root" \
        "--dir=$root" "--di $root" "-sC $root" "-sC$root" "-ksC $root" "-f Makefile -C $root"; do
        # shellcheck disable=SC2086  # each shape is its own word list
        run escape make $shape -n help
        [ "$status" -ne 0 ] || fail "make $shape -n help was not blocked"
        n=$((n + 1))
    done
    run escape sh -c 'cd /tmp && make -C"$1" -n help' _ "$root"
    [ "$status" -ne 0 ]
    n=$((n + 1))
    [ "$(grep -c 'make .*-n help' "$PRIVATE_LEDGER")" -eq "$n" ]
}

@test "sandbox: a make in the tree survives a callee that REPLACES PATH" {
    # REAL_TREE_MAKE_OK: deliberate escapes, recorded in a private ledger
    # Started from outside the tree, so only the directory make is given counts.
    cd "$BATS_TEST_TMPDIR" || return 1
    run escape env PATH="/usr/bin:/bin" bash -c 'cd "$1" && make -n help' _ "$HELIX_TEST_REPO_ROOT"
    [ "$status" -ne 0 ]
    # path_without_jobpool keeps the guard while it drops the jobpool blocker.
    run escape env PATH="$(path_without_jobpool)" make -C "$HELIX_TEST_REPO_ROOT" -n help
    [ "$status" -ne 0 ]
    PATH="$(path_without_jobpool)" run type -P jobpool
    [ "$status" -ne 0 ]
    [ "$(grep -c 'make .*-n help' "$PRIVATE_LEDGER")" -eq 2 ]
}

@test "sandbox: a make in scratch_tree, or asking make about itself, runs" {
    # REAL_TREE_MAKE_OK: make --version in the tree is allowed, and asserted here
    run --separate-stderr escape make -C "$(scratch_tree)" --no-print-directory print-var-LVGL_DIR
    echo "stdout: [$output]"
    echo "stderr: [$stderr]"
    [ "$status" -eq 0 ]
    [ "${lines[${#lines[@]}-1]}" = lib/lvgl ]
    run escape bash -c 'cd "$HELIX_TEST_REPO_ROOT" && make --version'
    [ "$status" -eq 0 ]
    contains "GNU Make" "$output"
    [ ! -s "$PRIVATE_LEDGER" ]
}

# `# REAL_TREE_MAKE_OK: <reason>` inside the @test that needs it, which exempts
@test "sandbox: the lint's exemption ends with the marked test's body" {
    local f="$BATS_TEST_TMPDIR/synthetic.bats"
    # Split words keep the fixture's lines from matching the lint over this file.
    local mk='ma''ke' ok='REAL_TREE_MAKE''_OK:'
    printf '%s\n' \
        '@test "marked" {' \
        "    # $ok reviewed" \
        "    (cd \"\$REPO\" && $mk -n help)" \
        '}' \
        '' \
        'helper_after() {' \
        "    (cd \"\$REPO\" && $mk -n help)" \
        '}' \
        '' \
        'semicolon() {' \
        "    cd \"\$ROOT\"; $mk -n help" \
        '}' > "$f"
    . "$BATS_TEST_DIRNAME/../../scripts/code_lint.sh"
    run real_tree_make_offenders "$f"
    lacks "synthetic.bats:3:" "$output"
    contains "synthetic.bats:7:" "$output"
    contains "synthetic.bats:11:" "$output"

    # The lint reads every .bats file and helpers.bash under tests/shell.
    mkdir -p "$BATS_TEST_TMPDIR/root/tests/shell"
    cp "$f" "$BATS_TEST_TMPDIR/root/tests/shell/"
    : > "$BATS_TEST_TMPDIR/root/tests/shell/helpers.bash"
    cd "$BATS_TEST_TMPDIR/root" || return 1
    run lint_bats_real_tree_make
    [ "$status" -eq 1 ]
    contains "tests/shell/synthetic.bats:7:" "$output"
}

@test "sandbox: a killall is blocked and recorded: bare, from sh, and under a replaced PATH" {
    echo 'killall helix-screen' > "$BATS_TEST_TMPDIR/escape.sh"
    run escape killall helix-screen
    [ "$status" -ne 0 ]
    # sh does not import bash's exported functions, so only PATH covers this.
    run escape sh "$BATS_TEST_TMPDIR/escape.sh"
    [ "$status" -ne 0 ]
    run escape env PATH="/usr/bin:/bin" bash -c 'killall helix-screen'
    [ "$status" -ne 0 ]
    [ "$(grep -c 'killall helix-screen' "$PRIVATE_LEDGER")" -eq 3 ]
}

@test "sandbox: a test's own mock wins and is never recorded" {
    mock_command_script "killall" 'exit 0'
    run escape killall helix-screen
    [ "$status" -eq 0 ]
    [ ! -s "$PRIVATE_LEDGER" ]
}

@test "sandbox: nothing lands in the gap between the two layers" {
    local offenders
    offenders=$(awk '
        FNR == 1 || /^@test/ { reviewed = 0 }
        /sandbox-gap-reviewed/ { reviewed = 1 }
        /(^|[^A-Za-z_])PATH=/ {
            if ($0 ~ /^[[:space:]]*#/) next
            if ($0 ~ /\$\{?PATH|HELIX_TEST_SANDBOX_BIN/) next
            if ($0 !~ /env -i|(^|[^-A-Za-z_\/])(sh|dash|busybox)[[:space:]]/) next
            if (reviewed) next
            printf "%s:%d:%s\n", FILENAME, FNR, $0
        }
    ' "$BATS_TEST_DIRNAME"/*.bats "$BATS_TEST_DIRNAME/helpers.bash")
    [ -z "$offenders" ] || fail "PATH replaced for a callee that also loses the function layer:
$offenders"
}
