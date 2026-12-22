#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_clang_diagnostics.py - the clang/GCC divergence
# gate. It ran without a meta-suite, which is exactly how its .c
# misclassification shipped: generated font data under assets/fonts/ compiles
# as C (-std=c11), the gate replayed those command lines through clang++, and
# the resulting "invalid argument '-std=c11' not allowed with 'C++'" wall only
# surfaced at push time - the pre-commit hook deliberately skips this gate as
# too slow, so nothing else sees it fail. These pin both halves of its
# contract: the files it must stay quiet about, and the TU it must still fail
# on.
#
# The fixtures build their own compile database in bats tmp space via
# --compile-db-dir. Earlier versions put forged .ccj fragments under build/obj
# (the production glob root): a bats run killed between setup and teardown
# left them there, and every later --all audit failed on the deliberately
# broken TU - plus a make completing inside the window could bake them into
# compile_commands.json. A private database also means these tests need no
# prior build, so CI's bare checkout runs them instead of skipping.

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

# The catch half: a TU clang cannot parse must fail the gate, not pass
# quietly. The forged .ccj (what mk/rules.mk's emit-compile-command writes per
# TU at compile time) points the gate at a deliberately broken .cpp.
@test "gate fails on a TU clang cannot parse" {
    cat > "$FIXTURE_DIR/broken.cpp" <<'EOF'
int main() { this is not c++ }
EOF
    cat > "$FIXTURE_DIR/broken.ccj" <<EOF
{"directory": "$FIXTURE_DIR", "file": "broken.cpp", "command": "g++ -std=c++17 -c broken.cpp"}
EOF
    run python3 "$GATE" --compile-db-dir "$FIXTURE_DIR" "$FIXTURE_DIR/broken.cpp"
    if grep -qF "SKIP:" <<<"$output"; then
        skip "clang unavailable"
    fi
    [ "$status" -ne 0 ]
}

# The distinction the skip must not collapse: at the current version the
# command describes today's build, so clang's verdict is about the code and a
# failure is real.
@test "gate still fails a broken TU whose compile command is current" {
    cat > "$FIXTURE_DIR/guarded.cpp" <<'EOF'
int main() { this is not c++ }
EOF
    write_fragment current "$CURRENT_VERSION" -DHELIX_HAS_FIXTURE_FEATURE=1

    run python3 "$GATE" --compile-db-dir "$FIXTURE_DIR" "$FIXTURE_DIR/guarded.cpp"
    if grep -qF "SKIP:" <<<"$output"; then
        skip "clang unavailable"
    fi
    [ "$status" -ne 0 ]
    refute grep -qF "stale compile command" <<<"$output"
}

# The native build compiles src/ and include/; firmware/ is built by the ESP-IDF
# job and never appears in this compile database. Treating that absence as an
# unbuilt tree makes the gate unsatisfiable for a firmware-only change - the
# remedy it prints ("build and re-run") cannot put those TUs in the database.
# These pin the split: firmware alone is not a finding, and it must never mask a
# native file that genuinely went unchecked.
@test "gate passes a firmware-only change it cannot compile here" {
    run python3 "$GATE" --compile-db-dir "$FIXTURE_DIR" \
        firmware/helixscreen-esp32/components/helixapp/app_boot.cpp
    [ "$status" -eq 0 ]
    grep -qF "built by the ESP-IDF job" <<<"$output"
}

@test "a firmware file does not mask a native file the gate never checked" {
    # An empty make root has no rule for the file, so nothing supplies its flags.
    run python3 "$GATE" --compile-db-dir "$FIXTURE_DIR" --make-root "$FIXTURE_DIR" \
        src/printer/ams_state.cpp \
        firmware/helixscreen-esp32/components/helixapp/app_boot.cpp
    [ "$status" -ne 0 ]
}

# --- flags for a tree whose database cannot describe it --------------------
#
# A --no-build worktree carries a database copied from another tree, stamped
# with another version, so every entry in it is stale. The gate asks make for
# the command instead (scripts/compile_command.py). FIXTURE_DIR stands in for
# the tree here: its Makefile prints the command a rule would run, and its
# compile-prereqs leaves a mark, so these never run make in the tree under test.

# $1 = the compile-prereqs recipe (default: leave a mark and succeed)
write_fixture_makefile() {
    local prereqs="${1:-@touch prereqs.made}"
    printf '%s\n' \
        'print-compile-command:' \
        '	@for f in $(F); do echo "c++ -std=c++17 -DHELIX_HAS_FIXTURE_FEATURE=1 -c $$f"; done' \
        'compile-prereqs:' \
        "	$prereqs" > "$FIXTURE_DIR/Makefile"
}

# The red half: what clang rejects in that TU fails the gate. Narrowing a
# non-constant inside braces is a warning under g++ and an error under clang.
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

# --- which files a default run checks --------------------------------------
#
# The gate's default scope, and decl_ui's call (which passes no files), diff
# against the branch's fork point. Measured against main, a branch cut from a
# release branch is handed every file where the release and main differ.

# A repo of its own: the gate takes its root from its own path, so it and the
# modules it imports are copied in. src/rel.cpp is release-only work and
# src/fix.cpp the branch's own change; with no database and no Makefile here,
# every TU the gate selects is named as unchecked, which shows its scope.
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

# --- another session building in the tree -----------------------------------
#
# compile-prereqs is a make in the tree being checked. A peer's live build claim
# on that tree means a second make there would rewrite stamps and headers under
# its compilers, so the gate refuses and says how to run anyway.

# $1 = held-by-other's exit status for the fixture's helix-claim
write_fixture_claim() {
    mkdir -p "$FIXTURE_DIR/scripts"
    printf '%s\n' '#!/bin/sh' \
        '[ "$1" = held-by-other ] || exit 2' \
        'echo "LIVE build:$2 owner=peer-session"' \
        "exit $1" > "$FIXTURE_DIR/scripts/helix-claim"
    chmod +x "$FIXTURE_DIR/scripts/helix-claim"
}

# --- sources deleted since the last build ------------------------------------
#
# .d files and database entries outlive the sources they name. A header's
# fan-out must not hand a deleted dependent to make, whose rule prints a command
# for any path, or to clang, which reports the missing file as a finding.

