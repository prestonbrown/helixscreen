#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for scripts/check_thumbnail_cache_guard.py — the gate that keeps
# src/ off ThumbnailCache's unguarded legacy overloads.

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

