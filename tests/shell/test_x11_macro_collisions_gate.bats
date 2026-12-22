#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_x11_macro_collisions.py: a C++ name that an
# <X11/X.h> object-like macro would rewrite (`Foo::None`, `enum { None }`) in a
# file preprocessed after an SDL/X11 include. The include walk is order-aware,
# so the same `::None` is fatal after <SDL.h> and fine before it; that ordering
# and the platform-guard exception are what keep the gate from crying wolf.

GATE="scripts/check_x11_macro_collisions.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    REPO_ROOT="$PWD"
    load helpers
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    rm -rf "$WORK"
    mkdir -p "$WORK/src" "$WORK/include"
    cat > "$WORK/include/scope.h" <<'EOF'
#pragma once
enum class Scope { Nothing, Solid };
EOF
}

gate() {
    run python3 "$REPO_ROOT/$GATE" --repo-root "$WORK" --list "$@"
}

# shapes that must be CAUGHT

@test "flags a qualified None after an SDL include in the same unit" {
    cat > "$WORK/src/render.cpp" <<'EOF'
#include "scope.h"
#include <SDL.h>
void f() { auto s = Scope::None; }
EOF
    gate
    [ "$status" -eq 1 ]
    contains "src/render.cpp:3: [qualified] \`None\`" "$output"
}

# idioms that must stay QUIET

