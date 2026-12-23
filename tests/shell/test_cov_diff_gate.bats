#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-test for scripts/cov_diff.py, which reports changed lines the suite never
# executed. It builds a real gcc --coverage binary so the gcov JSON handling is
# exercised.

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
