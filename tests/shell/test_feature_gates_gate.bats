#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_feature_gates.py: every HELIX_HAS_* default lives
# in include/helix_features.h, since an undefined gate silently compiles out.

load helpers

GATE="scripts/check_feature_gates.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/tree"
    mkdir -p "$ROOT/include" "$ROOT/src/ui" "$ROOT/mk" "$ROOT/android/app/jni" \
        "$ROOT/firmware/helixscreen-esp32/components/helixapp"
    cat > "$ROOT/include/helix_features.h" <<'EOF'
#pragma once
// Label printing.
#ifndef HELIX_HAS_LABEL_PRINTER
#define HELIX_HAS_LABEL_PRINTER 1
#endif
EOF
    cat > "$ROOT/src/ui/panel.cpp" <<'EOF'
// HELIX_HAS_NOT_A_GATE in prose is not a use.
#if HELIX_HAS_LABEL_PRINTER
int label = 1;
#endif
#ifdef HELIX_HAS_SOUND
int sound = 1;
#endif
EOF
    : > "$ROOT/Makefile"
    : > "$ROOT/android/app/jni/CMakeLists.txt"
    : > "$ROOT/firmware/helixscreen-esp32/components/helixapp/CMakeLists.txt"
}

@test "a clean fixture passes, and prose and probed presence flags stay quiet" {
    run python3 "$GATE" --root "$ROOT"
    [ "$status" -eq 0 ] || fail "$output"
}

@test "each wrong use or default of a gate is refused and named" {
    local row file text want header="$ROOT/include/helix_features.h"
    cp "$header" "$ROOT/header.orig"
    for row in \
        'src/ui/widget.cpp|#if HELIX_HAS_WIDGET_X\nint x;\n#endif|src/ui/widget.cpp:1' \
        'include/helix_features.h|#define HELIX_HAS_LABEL_PRINTER 1|#ifndef' \
        'include/helix_features.h|#ifndef HELIX_HAS_LABEL_PRINTER\n#define HELIX_HAS_LABEL_PRINTER 1 // on\n#endif|Makefile' \
        'src/ui/local.cpp|#ifndef HELIX_HAS_LABEL_PRINTER\n#define HELIX_HAS_LABEL_PRINTER 0\n#endif|src/ui/local.cpp' \
        'src/ui/local.cpp|#define HELIX_HAS_LABEL_PRINTER 0|src/ui/local.cpp:1' \
        'src/ui/local.cpp|#ifdef HELIX_HAS_LABEL_PRINTER\nint x;\n#endif|src/ui/local.cpp:1' \
        'Makefile|CXXFLAGS += -DHELIX_HAS_LABEL_PRINTR=0|HELIX_HAS_LABEL_PRINTR' \
        'firmware/helixscreen-esp32/components/helixapp/CMakeLists.txt|target_compile_definitions(lib PRIVATE\n    HELIX_HAS_SOUND=0)|#ifdef'; do
        IFS='|' read -r file text want <<<"$row"
        cp "$ROOT/header.orig" "$header"
        rm -f "$ROOT/src/ui/local.cpp" "$ROOT/src/ui/widget.cpp"
        : > "$ROOT/Makefile"
        printf '%b\n' "$text" > "$ROOT/$file"
        run python3 "$GATE" --root "$ROOT"
        [ "$status" -eq 1 ] && contains "$want" "$output" || { echo "row: $row"; echo "$output"; return 1; }
    done
}

@test "a missing header fails closed instead of passing an empty check" {
    rm "$ROOT/include/helix_features.h"
    run python3 "$GATE" --root "$ROOT"
    [ "$status" -eq 2 ] || fail "$output"
}
