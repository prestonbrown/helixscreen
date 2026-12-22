#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_thumbnail_cache_guard.py — the gate that keeps
# src/ off ThumbnailCache's unguarded legacy overloads.
#
# The gate exists because the legacy overloads take no ThumbnailLoadContext.
# The context is what lets fetch() drop a superseded on_success; without it an
# in-flight download that has already been outdated still lands and overwrites
# a NEWER thumbnail. The overloads stay public only because 7 test call sites
# exercise them deliberately, so the compiler cannot enforce this.
#
# Both halves of the contract are pinned here. The positive half is every
# spelling of the legacy call, including the multi-line form the real call
# sites use and the alias receiver (`auto& cache = get_thumbnail_cache()`) that
# a receiver-blind grep would miss. The negative half is the guarded idiom
# actually in the tree, plus the three places the legacy calls are correct
# code: thumbnail_cache.cpp, tests/, and comments. A gate that fires on those
# is a gate that gets switched off.

GATE="scripts/check_thumbnail_cache_guard.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/thumb_guard"
    mkdir -p "$FIXTURE_DIR"
}

# Write $2 into a fixture .cpp and run the gate over that file alone.
run_gate() {
    local name="$1" body="$2"
    printf '%s\n' "$body" > "$FIXTURE_DIR/$name.cpp"
    run python3 "$GATE" "$FIXTURE_DIR/$name.cpp"
}

# Write $2 into a fixture at relative path $1 (dirs created) and run the gate.
run_gate_at() {
    local rel="$1" body="$2"
    mkdir -p "$FIXTURE_DIR/$(dirname "$rel")"
    printf '%s\n' "$body" > "$FIXTURE_DIR/$rel"
    run python3 "$GATE" "$FIXTURE_DIR/$rel"
}

# the shapes that reintroduce the stale-write bug

@test "flags the legacy fetch even when the arguments are on later lines" {
    # Every real call site in src/ wraps like this, so a single-line matcher
    # would report the tree clean while the bug sat in it.
    run_gate legacy_fetch_wrapped '
void Panel::load() {
    get_thumbnail_cache().fetch(
        api_,
        relative_path,
        on_ok,
        on_err);
}'
    [ "$status" -eq 1 ]
    contains ':3:' "$output"
    [[ "$output" == *"unguarded ThumbnailCache::fetch()"* ]]
}

@test "flags a legacy call reached through an aliased receiver" {
    # `auto& cache = get_thumbnail_cache();` is how two src/ files spell it, so
    # matching only the literal singleton call would miss them.
    run_gate alias_receiver '
void Overlay::load() {
    auto& cache = get_thumbnail_cache();
    std::string cached = cache.get_if_cached(thumb_rel_path);
}'
    [ "$status" -eq 1 ]
    contains ':4:' "$output"
    [[ "$output" == *"unguarded ThumbnailCache::get_if_cached()"* ]]
}

# the idioms it must stay quiet about

# the tree itself

# the gate can actually fail

# --staged-only content
#
# --staged-only picks its file SET from `git diff --cached`, but must read
# each file's STAGED content (the index blob), not the working tree. Stage a
# violation and then revert the working file to something clean, and a gate
# that reads the working tree reports nothing while the bad blob commits.

GATE_ABS="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)/scripts/check_thumbnail_cache_guard.py"

setup_tmp_repo() {
    TMP_REPO="$(mktemp -d "${BATS_TEST_TMPDIR:-${BATS_TMPDIR:-/tmp}}/thumb-guard-XXXXXX")"
    cd "$TMP_REPO" || return 1
    git init -q
    git config user.email "test@example.com"
    git config user.name "Test"
    mkdir -p src/ui
    printf 'void f() {\n    int x = 1;\n}\n' > src/ui/foo.cpp
    git add -A && git commit -qm base
}

