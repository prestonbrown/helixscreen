#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for check_doc_refs.py --devel: the docs/devel dead-path and
# dead-link gate added for the architecture overhaul.

load helpers

setup() {
    CHECK="$BATS_TEST_DIRNAME/../../scripts/check_doc_refs.py"
    FIX="$BATS_TEST_TMPDIR/devel"
    mkdir -p "$FIX"
}

@test "devel: dead paths and dead links are reported, live ones are not" {
    mkdir -p "$BATS_TEST_TMPDIR/src"
    seq 50 > "$BATS_TEST_TMPDIR/src/zz_fixture_real.cpp"
    echo x > "$FIX/other.md"
    # The `:42` suffix names a line; the gate strips it and checks the file.
    cat > "$FIX/doc.md" <<'EOF'
See `src/zz_fixture_real.cpp` and `src/zz_fixture_real.cpp:42` and
[the other doc](other.md#section). Glob `src/*.cpp` and `<placeholder>` are skipped.
Cites `src/zz_fixture_missing_thing.cpp` and [gone](nope.md).
EOF
    run python3 "$CHECK" --devel "$FIX/doc.md"
    [ "$status" -eq 1 ]
    contains "zz_fixture_missing_thing.cpp" "$output"
    contains "nope.md" "$output"
    lacks "zz_fixture_real" "$output"
    lacks "other.md" "$output"
}
