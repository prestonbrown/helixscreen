#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Proves the host sandbox in setup_suite.bash is active and catches an escape
# across each boundary a test can cross.
#
# Every escape here is deliberate, so each one redirects the ledger to a private
# file. A blocked call recorded in the suite ledger fails the run, and these
# tests must not do that.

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

@test "sandbox: the suite installed a shim directory and a ledger" {
    [ -n "$HELIX_TEST_SANDBOX_BIN" ]
    [ -d "$HELIX_TEST_SANDBOX_BIN" ]
    [ -n "$HELIX_TEST_SANDBOX_LEDGER" ]
    case ":$PATH:" in
        *":$HELIX_TEST_SANDBOX_BIN:"*) ;;
        *) fail "sandbox bin is not on PATH: $PATH" ;;
    esac
}

@test "sandbox: every documented command has a shim on PATH" {
    local cmd
    for cmd in $SANDBOX_COMMANDS_DOC; do
        [ -x "$HELIX_TEST_SANDBOX_BIN/$cmd" ] || fail "no shim for $cmd"
    done
}

# --- make stays out of the tree under test ----------------------------------

# Each shape here reaches the tree on purpose, so each test carries the
# lint's reviewed-exception marker.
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
    # Parsing the Makefile can talk on either stream before the recipe runs:
    # $(shell) diagnostics on stderr, and $(info) notes such as the clang++ ->
    # g++ fallback on stdout. The value is the last line of stdout.
    [ "${lines[${#lines[@]}-1]}" = lib/lvgl ]
    run escape bash -c 'cd "$HELIX_TEST_REPO_ROOT" && make --version'
    [ "$status" -eq 0 ]
    contains "GNU Make" "$output"
    [ ! -s "$PRIVATE_LEDGER" ]
}

# The guard is a PATH shim plus a bash function, so `env PATH=<no sandbox>
# make` run from a directory named by a variable holding the tree escapes both.
# This catches that shape in the source. A reviewed exception writes
# `# REAL_TREE_MAKE_OK: <reason>` inside the @test that needs it, which exempts
# that test's body and nothing else: the exemption ends at the body's closing
# `}`, so a helper defined after it is still checked. The lint is
# real_tree_make_offenders in scripts/code_lint.sh; qc_test_lint runs it over
# this directory (lint_bats_real_tree_make), and the cases below pin it.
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

# --- the deliberate escapes -------------------------------------------------

@test "sandbox: a bare killall is blocked and recorded" {
    run escape killall helix-screen
    [ "$status" -ne 0 ]
    grep -q 'killall helix-screen' "$PRIVATE_LEDGER"
}

@test "sandbox: an escape from a non-bash callee is blocked by the PATH shim" {
    # sh does not import bash's exported functions, so only PATH covers this.
    cat > "$BATS_TEST_TMPDIR/escape.sh" <<'ESC'
killall helix-screen
ESC
    run escape sh "$BATS_TEST_TMPDIR/escape.sh"
    [ "$status" -ne 0 ]
    grep -q 'killall helix-screen' "$PRIVATE_LEDGER"
}

@test "sandbox: an escape survives a callee that REPLACES PATH" {
    # The exported function layer is what holds here: the shim directory is gone
    # from PATH, which is what a script hardening PATH with the stock system
    # directories first also does.
    run escape env PATH="/usr/bin:/bin" bash -c 'killall helix-screen'
    [ "$status" -ne 0 ]
    grep -q 'killall helix-screen' "$PRIVATE_LEDGER"
}

# --- the sandbox must not get in a legitimate test's way --------------------

@test "sandbox: a test's own mock wins and is never recorded" {
    mock_command_script "killall" 'exit 0'
    run escape killall helix-screen
    [ "$status" -eq 0 ]
    [ ! -s "$PRIVATE_LEDGER" ]
}

# --- the residual gap, pinned shut ------------------------------------------

@test "sandbox: nothing lands in the gap between the two layers" {
    # The PATH layer is lost at a callee that REPLACES PATH instead of
    # prepending to it. The function layer is lost where bash functions do not
    # travel: a non-bash callee, or a scrubbed environment. A line that does
    # both at once is the one shape neither layer covers.
    #
    # A reviewed exception writes the marker below inside the @test that needs
    # it, which exempts that test and nothing else.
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

