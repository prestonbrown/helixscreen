#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_clang_diagnostics.py, the clang/GCC divergence
# gate. Each case uses its own compile database (--compile-db-dir) in the bats
# temp dir, so none needs a prior build.

load helpers

GATE="scripts/check_clang_diagnostics.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/clang-gate-db"
    rm -rf "$FIXTURE_DIR"
    mkdir -p "$FIXTURE_DIR"
    CURRENT_VERSION="$(cat VERSION.txt)"
}

# A TU whose only declaration sits behind a feature macro. Compiled with the
# -D the build passes today it is clean; compiled without it every use is an
# unknown type. That is the shape of a compile command recorded before the
# flag existed.
write_guarded_tu() {
    cat > "$FIXTURE_DIR/guarded.cpp" <<'EOF'
#ifdef HELIX_HAS_FIXTURE_FEATURE
struct FixtureFeature {
    int value;
};
#endif
int main() {
    FixtureFeature f{};
    return f.value;
}
EOF
}

# $1 = fragment basename, $2 = recorded version, $3... = extra flags
write_fragment() {
    local name="$1" version="$2"
    shift 2
    cat > "$FIXTURE_DIR/$name.ccj" <<EOF
{"directory": "$FIXTURE_DIR", "file": "guarded.cpp", "command": "g++ -std=c++17 -DHELIX_VERSION='\"$version\"' -DHELIX_VERSION_PATCH=${version##*.} $* -c guarded.cpp -o $name.o"}
EOF
}

teardown() {
    rm -rf "$FIXTURE_DIR"
}

# firmware/ is built by the ESP-IDF job and is never in this database.
@test "a firmware-only change passes, but does not mask an unchecked native file" {
    local fw=firmware/helixscreen-esp32/components/helixapp/app_boot.cpp
    run python3 "$GATE" --compile-db-dir "$FIXTURE_DIR" "$fw"
    [ "$status" -eq 0 ]
    contains "built by the ESP-IDF job" "$output"
    # An empty make root has no rule for the file, so nothing supplies its flags.
    run python3 "$GATE" --compile-db-dir "$FIXTURE_DIR" --make-root "$FIXTURE_DIR" \
        src/printer/ams_state.cpp "$fw"
    [ "$status" -ne 0 ]
}

# A database stamped with another version is stale; the gate then asks make for
# the command (scripts/compile_command.py). FIXTURE_DIR stands in for the tree.

# $1 = the compile-prereqs recipe (default: leave a mark and succeed)
write_fixture_makefile() {
    local prereqs="${1:-@touch prereqs.made}"
    printf '%s\n' \
        'print-compile-command:' \
        '	@for f in $(F); do echo "c++ -std=c++17 -DHELIX_HAS_FIXTURE_FEATURE=1 -c $$f"; done' \
        'compile-prereqs:' \
        "	$prereqs" > "$FIXTURE_DIR/Makefile"
}

# lib/ headers are system headers, which no .d file lists.
@test "a changed library header is checked through the source files that name it" {
    cat > "$FIXTURE_DIR/user.ccj" <<EOF
{"directory": "$PWD", "file": "src/update/release_signature.cpp", "command": "g++ -std=c++17 -DHELIX_VERSION='\"$CURRENT_VERSION\"' -DHELIX_VERSION_PATCH=0 -c src/update/release_signature.cpp -o user.o"}
EOF
    run python3 "$GATE" --compile-db-dir "$FIXTURE_DIR" lib/mldsa-native/helix_mldsa_config.h
    if grep -qF "SKIP:" <<<"$output"; then
        skip "clang unavailable"
    fi
    contains "clang syntax check: 1 TU(s)" "$output"
}

# Narrowing inside braces is a warning under g++ and an error under clang.
@test "a make-derived command fails the gate on code clang rejects" {
    write_guarded_tu
    cat >> "$FIXTURE_DIR/guarded.cpp" <<'EOF'
void clang_only(double d) {
    int narrowed[] = {d};
    (void)narrowed;
}
EOF
    write_fragment stale 0.99.1
    write_fixture_makefile

    run python3 "$GATE" --compile-db-dir "$FIXTURE_DIR" --make-root "$FIXTURE_DIR" \
        "$FIXTURE_DIR/guarded.cpp"
    if grep -qF "SKIP:" <<<"$output"; then
        skip "clang unavailable"
    fi
    [ "$status" -ne 0 ]
    grep -qF "cannot be narrowed" <<<"$output"
}

# The default scope diffs against the branch's fork point. The repo gets copies
# of the gate's modules; with no database every selected TU is named unchecked.
two_trunk_repo() {
    WORK="$BATS_TEST_TMPDIR/repo"
    mkdir -p "$WORK/scripts" "$WORK/src"
    for f in check_clang_diagnostics.py compile_command.py diff_base.py \
             merge_compile_commands.py syntax_check.py; do
        cp "scripts/$f" "$WORK/scripts/"
    done
    cp VERSION.txt "$WORK/"
    git -C "$WORK" init -q
    git -C "$WORK" config user.email t@t
    git -C "$WORK" config user.name t
    printf 'int base() { return 0; }\n' > "$WORK/src/base.cpp"
    git -C "$WORK" add -A
    git -C "$WORK" commit -qm base
    git -C "$WORK" branch -M main
    git -C "$WORK" checkout -q -b release/1.0
    printf 'int rel() { return 10; }\n' > "$WORK/src/rel.cpp"
    git -C "$WORK" add src/rel.cpp
    git -C "$WORK" commit -qm "release-only work"
    git -C "$WORK" checkout -q main
    printf 'int trunk() { return 1; }\n' > "$WORK/src/trunk.cpp"
    git -C "$WORK" add src/trunk.cpp
    git -C "$WORK" commit -qm "trunk work"
    git -C "$WORK" checkout -q -b fix/on-release release/1.0
    printf 'int fix() { return 2; }\n' > "$WORK/src/fix.cpp"
    git -C "$WORK" add src/fix.cpp
    git -C "$WORK" commit -qm "the branch's change"
}

@test "a branch off a release branch checks its own changes, not the release's" {
    two_trunk_repo
    run bash -c "cd '$WORK' && python3 scripts/check_clang_diagnostics.py"
    if grep -qF "SKIP:" <<<"$output"; then
        skip "clang unavailable"
    fi
    grep -qF "merge-base with release/1.0" <<<"$output"
    grep -qE "^ +src/fix\.cpp$" <<<"$output"
    refute grep -qF "src/rel.cpp" <<<"$output"
}
