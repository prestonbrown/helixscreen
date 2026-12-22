#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/cov_diff.py — the screen that asks which changed lines
# the suite actually executed.
#
# It is a SCREEN, not a verdict, and the tests below pin both sides of that.
# The catch half: a changed line no test runs cannot be tested, and a changed
# file not linked into the test binary is worse still. The quiet half: an
# executed line is reported clean even when nothing asserts on it, because this
# tool genuinely cannot see that — `make mutate-diff` is what can.
#
# These build a real instrumented binary with gcc --coverage rather than a
# fixture .gcda, because the thing most likely to break is the gcov JSON
# handling, and a hand-written fixture would only test the parser against
# itself.

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    REPO_ROOT="$PWD"
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    rm -rf "$WORK"; mkdir -p "$WORK/scripts" "$WORK/src" "$WORK/build/obj-cov"
    cp "$REPO_ROOT/scripts/cov_diff.py" "$WORK/scripts/"
    # cov_diff.py imports its base resolution from beside itself, so a fixture
    # that copies one without the other has no script to run at all.
    cp "$REPO_ROOT/scripts/diff_base.py" "$WORK/scripts/"

    cat > "$WORK/src/calc.cpp" <<'EOF'
int classify(int n) {
    if (n > 0) {
        return 1;
    }
    return 0;
}
int main() { return classify(5) == 1 ? 0 : 1; }
EOF
    git -C "$WORK" init -q
    git -C "$WORK" config user.email t@t
    git -C "$WORK" config user.name t
    git -C "$WORK" add src/calc.cpp scripts/cov_diff.py
    git -C "$WORK" commit -qm base
    BASE=$(git -C "$WORK" rev-parse HEAD)
}

# Compile with coverage into the layout cov_diff.py expects, run it to emit
# .gcda, and leave the tree at whatever src/calc.cpp currently says.
build_and_run() {
    ( cd "$WORK" && g++ -std=c++17 --coverage -fprofile-abs-path \
        -c src/calc.cpp -o build/obj-cov/calc.o 2>/dev/null &&
      g++ --coverage build/obj-cov/calc.o -o build/prog 2>/dev/null &&
      ./build/prog )
}

@test "a changed line the run never executes is reported" {
    cat > "$WORK/src/calc.cpp" <<'EOF'
int classify(int n) {
    if (n > 0) {
        return 1;
    }
    if (n < -999) {
        return 42;
    }
    return 0;
}
int main() { return classify(5) == 1 ? 0 : 1; }
EOF
    build_and_run
    cd "$WORK" && run python3 scripts/cov_diff.py --base "$BASE" --list
    [ "$status" -eq 1 ]
    contains "never executed" "$output"
    [[ "$output" == *"calc.cpp"* ]]
}

# --- diff base ------------------------------------------------------------
#
# The base decides what the report is ABOUT. Taking main when the branch was cut
# from a release branch hands the report everything that release branch has done
# since the two diverged, as though this change had touched it: other people's
# files, named as never executed or not linked, with nothing in the output
# saying the scope is wrong.
#
# The fixture below is that shape in miniature: a trunk and a release branch that
# both moved after they parted, and a feature branch cut from each in turn. A
# report measured against the wrong one of the two carries the other's work,
# which is what these tests look for. The resolution itself lives in
# scripts/diff_base.py and is shared with mutate_diff.py, whose gate pins the
# same behaviours.

cov()      { ( cd "$WORK" && python3 scripts/cov_diff.py --base "$BASE" "$@" ); }
# No --base: the script has to work out for itself what this branch was cut from.
cov_auto() { ( cd "$WORK" && python3 scripts/cov_diff.py "$@" ); }

two_trunks() {
    git -C "$WORK" branch -M main
    git -C "$WORK" checkout -q -b release/1.0
    printf 'int r(void) { return 10; }\n' > "$WORK/src/rel.cpp"
    git -C "$WORK" add src/rel.cpp
    git -C "$WORK" commit -qm "release-only work"
    git -C "$WORK" checkout -q main
    printf 'int m(void) { return 1; }\n' > "$WORK/src/trunk.cpp"
    git -C "$WORK" add src/trunk.cpp
    git -C "$WORK" commit -qm "trunk work"
    git -C "$WORK" checkout -q -b fix/on-release release/1.0
}

# The change under test, written so the run leaves one branch of it unexecuted.
# A fully covered change is reported only as a count, and these tests need the
# FILE named so its presence or absence in the report is observable.
uncovered_change() {
    cat > "$WORK/src/calc.cpp" <<'EOF'
int classify(int n) {
    if (n > 0) {
        return 1;
    }
    if (n < -999) {
        return 42;
    }
    return 0;
}
int main() { return classify(5) == 1 ? 0 : 1; }
EOF
}

