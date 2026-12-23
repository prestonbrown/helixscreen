#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for scripts/check_pytest_asyncio_deps.py — the gate on async
# pytest support being declared, not just installed.

load helpers

GATE="scripts/check_pytest_asyncio_deps.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/py"
    MARKED='import pytest\n\n@pytest.mark.asyncio\nasync def test_async_case():\n    pass'
    BARE='async def test_unmarked():\n    pass'
    DECLARED='pytest>=8.0\npytest-asyncio>=0.23'
}

# row STATUS REQUIREMENTS SOURCE EXPECTED [EXTRA_FILE CONTENT]: build a tree and run
# the gate. REQUIREMENTS "-" means no requirements.txt.
row() {
    rm -rf "$ROOT"
    mkdir -p "$ROOT/suite"
    [ "$2" = "-" ] || printf '%b' "$2" > "$ROOT/requirements.txt"
    printf '%b\n' "$3" > "$ROOT/suite/test_thing.py"
    [ -z "${5-}" ] || printf '%b\n' "$6" > "$ROOT/$5"
    run python3 "$GATE" --root "$ROOT" --test-dir suite --list
    [ "$status" -eq "$1" ] && [[ "$output" == *"$4"* ]] \
        || { echo "row '$2 | $3 | ${5-} ${6-}': status $status, want $1 '$4': $output"; return 1; }
}

@test "flags an undeclared plugin and tests strict mode would skip" {
    row 1 'pytest>=8.0\n' "$MARKED" "async def functions are not natively supported"
    contains "test_async_case" "$output"
    row 1 '' "$MARKED" "does not declare it"
    row 1 '-' "$MARKED" "does not declare it"
    row 1 "$DECLARED" "$BARE" "test_unmarked (UNMARKED)"
    contains "SKIPS" "$output"
    row 1 "$DECLARED" 'class TestGroup:\n    async def test_inside(self):\n        pass' "TestGroup::test_inside"
    row 1 'pytest>=8.0\n' "$BARE" "does not declare it"
    contains "lack @pytest.mark.asyncio" "$output"
    row 1 'pytest>=8.0\n' "$BARE" "does not declare it" pytest.ini '[pytest]\nasyncio_mode = auto'
    row 1 "$DECLARED" "$BARE" "lack @pytest.mark.asyncio" pytest.ini '[pytest]\nasyncio_mode = strict'
}

@test "quiet on marked suites, auto mode, helpers and files pytest does not collect" {
    row 0 "$DECLARED" "$MARKED" "test_async_case (marked)"
    row 0 'pytest>=8.0\n' 'def test_sync_only():\n    pass' "no async tests"
    row 0 "$DECLARED" "import pytest\npytestmark = pytest.mark.asyncio\n$BARE" "OK"
    row 0 "$DECLARED" "import pytest\npytestmark = [pytest.mark.slow, pytest.mark.asyncio]\n$BARE" "OK"
    row 0 "$DECLARED" "$BARE" "OK" pytest.ini '[pytest]\nasyncio_mode = auto'
    row 0 "$DECLARED" "$BARE" "OK" pyproject.toml '[tool.pytest.ini_options]\nasyncio_mode = "auto"'
    row 0 "$DECLARED" "${MARKED/mark.asyncio/mark.asyncio(loop_scope=\"session\")}" "OK"
    row 0 'pytest-asyncio[docs]==0.24.0 ; python_version >= "3.9"\n' "$MARKED" "OK"
    row 0 "$DECLARED" 'import pytest\n@pytest.fixture\nasync def fix():\n    return 1\nasync def helper():\n    return 2' "no async tests"
    row 0 "$DECLARED" "$MARKED\n    async def inner():\n        pass" "1 async test"
    row 0 'pytest>=8.0\n' 'def test_sync_only():\n    pass' "no async tests" suite/conftest.py "$BARE"
    run python3 "$GATE" --root "$ROOT" --test-dir does_not_exist
    [ "$status" -eq 0 ]
    contains "no async tests" "$output"
}
