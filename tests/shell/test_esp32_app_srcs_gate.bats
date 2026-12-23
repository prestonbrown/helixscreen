#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_esp32_app_srcs.py. The firmware compiles a
# hand-kept subset of src/: every source is in app_srcs.txt or
# app_srcs_excluded.txt, compiled files make no throwing calls, and --link
# finds no symbol only an excluded file defines.

load helpers

GATE="scripts/check_esp32_app_srcs.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    # Fixture: a tiny src/ tree + manifest + exclusions, isolated from the repo.
    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/fw"
    mkdir -p "$ROOT/src/printer" "$ROOT/src/camera"
    touch "$ROOT/src/printer/compiled.cpp" \
          "$ROOT/src/printer/secretly_new.cpp" \
          "$ROOT/src/printer/excluded_one.cpp" \
          "$ROOT/src/camera/cam.cpp"
    # manifest: compiles compiled.cpp only
    printf 'src/printer/compiled.cpp\n' > "$ROOT/manifest.txt"
    # exclusions: one file + one whole dir
    printf 'src/printer/excluded_one.cpp  # reason\nsrc/camera/  # whole dir\n' > "$ROOT/excluded.txt"
}

run_gate() {
    run python3 "$GATE" \
        --manifest "$ROOT/manifest.txt" \
        --exclusions "$ROOT/excluded.txt" \
        --src-root "$ROOT/src"
}

# Decide the one undecided fixture file, so a test can start from a clean tree.
decide_all() {
    printf 'src/printer/compiled.cpp\nsrc/printer/secretly_new.cpp\n' > "$ROOT/manifest.txt"
}

@test "flags a src/ file in neither list, and one in both" {
    run_gate
    [ "$status" -eq 1 ]
    contains "secretly_new.cpp" "$output"
    contains "app_srcs_excluded.txt" "$output"

    decide_all
    printf 'src/printer/excluded_one.cpp\nsrc/printer/compiled.cpp\nsrc/camera/\n' > "$ROOT/excluded.txt"
    run_gate
    [ "$status" -eq 1 ]
    contains "BOTH app_srcs.txt and app_srcs_excluded.txt" "$output"
    contains "src/printer/compiled.cpp" "$output"
}

# The firmware is built with -fno-exceptions, so a throwing call aborts the board
# and no build catches it.
@test "flags every aborting call and try/catch/throw in a firmware-compiled file" {
    decide_all
    cat > "$ROOT/src/printer/compiled.cpp" <<'CPP'
int a = j.value("speed", 0);
auto b = j.at("name");
auto c = json::parse(text);
int d = std::stoi(s);
float e = std::any_cast<float>(value);
void f() {
    try {
        g();
    } catch (const std::exception& e) {
        throw std::runtime_error("x");
    }
}
#ifdef __cpp_exceptions
#else
    try {
#endif
CPP
    run_gate
    [ "$status" -eq 1 ]
    local row
    for row in "1: json .value" "2: json .at" "3: one-argument json::parse" "4: std::sto*" \
        "5: value-form std::any_cast" "7: try" "9: catch" "10: throw" "15: try"; do
        contains "src/printer/compiled.cpp:$row" "$output" || return 1
    done
    contains "exception_policy.h" "$output"
}

@test "non-throwing forms, comments, excluded files and desktop-only nets pass" {
    decide_all
    cat > "$ROOT/src/printer/compiled.cpp" <<'CPP'
auto c = json::parse(text, nullptr, false);
const float* e = std::any_cast<float>(&value);
auto o = maybe.value();
// j.value("speed", 0) would throw here
#if defined(__cpp_exceptions)
    try {
        g();
    } catch (...) {
    }
#else
    g();
#endif
#ifdef __cpp_exceptions
    throw std::runtime_error("desktop");
#endif
CPP
    printf 'int d = std::stoi(s);\n' > "$ROOT/src/printer/excluded_one.cpp"
    run_gate
    [ "$status" -eq 0 ] || fail "$output"
}

# --link (object level)
# compiled.cpp is listed and excluded_one.cpp is excluded; the objects are real,
# built here, so nm sees exactly what a native build would.

build_link_fixture() {
    printf 'int only_excluded_defines();\n' > "$ROOT/src/printer/excluded_one.h"
    printf '#include "excluded_one.h"\nint caller() { %s }\n' "$1" \
        > "$ROOT/src/printer/compiled.cpp"
    printf 'int only_excluded_defines() { return 7; }\n' > "$ROOT/src/printer/excluded_one.cpp"
    mkdir -p "$ROOT/obj/printer" "$ROOT/fwroot"
    # The native build has every subsystem on; the firmware CMakeLists below does not.
    c++ -DHELIX_HAS_CAMERA=1 -c "$ROOT/src/printer/compiled.cpp" -o "$ROOT/obj/printer/compiled.o"
    c++ -c "$ROOT/src/printer/excluded_one.cpp" -o "$ROOT/obj/printer/excluded_one.o"
    printf 'target_compile_definitions(${COMPONENT_LIB} PRIVATE\n    HELIX_HAS_CAMERA=0)\n' \
        > "$ROOT/CMakeLists.txt"
    printf 'max-edges: 0\n' > "$ROOT/link_baseline.txt"
}

run_link_gate() {
    run python3 "$GATE" --link \
        --manifest "$ROOT/manifest.txt" \
        --exclusions "$ROOT/excluded.txt" \
        --src-root "$ROOT/src" \
        --obj-root "$ROOT/obj" \
        --firmware-root "$ROOT/fwroot" \
        --baseline "$ROOT/link_baseline.txt"
}

@test "--link fails when a listed file calls a symbol only an excluded file defines" {
    build_link_fixture 'return only_excluded_defines();'
    run_link_gate
    [ "$status" -eq 1 ]
    contains "src/printer/compiled.cpp -> src/printer/excluded_one.cpp" "$output"
    contains "only_excluded_defines" "$output"
}

# compiled.cpp calls $1 through a C-linkage weak reference.
build_weak_ref_fixture() {
    build_link_fixture 'return 0;'
    printf '%s\n' "extern \"C\" __attribute__((weak)) int $1();" \
        "int caller() { return $1 ? $1() : 0; }" > "$ROOT/src/printer/compiled.cpp"
    c++ -c "$ROOT/src/printer/compiled.cpp" -o "$ROOT/obj/printer/compiled.o"
}

@test "--link reports a weak reference nothing in the firmware link defines" {
    build_weak_ref_fixture only_excluded_defines
    run_link_gate
    [ "$status" -eq 1 ]
    contains "src/printer/compiled.cpp  weak ref to undefined only_excluded_defines: resolves to null" "$output"
}

# A static member called by its qualified name inside a guarded branch, in a file
# whose live code also uses the bare member word for something else.
build_qualified_fixture() {
    printf '#pragma once\nstruct Tracker { static int load(); };\n' > "$ROOT/src/printer/excluded_one.h"
    printf '#include "excluded_one.h"\nint Tracker::load() { return 1; }\n' \
        > "$ROOT/src/printer/excluded_one.cpp"
    printf '#include <atomic>\n#include "excluded_one.h"\nstd::atomic<int> busy{0};\nint live() { return busy.load(); }\n%s\n' "$1" \
        > "$ROOT/src/printer/compiled.cpp"
    mkdir -p "$ROOT/obj/printer" "$ROOT/fwroot"
    c++ -DHELIX_HAS_CAMERA=1 -I"$ROOT/src/printer" -c "$ROOT/src/printer/compiled.cpp" -o "$ROOT/obj/printer/compiled.o"
    c++ -I"$ROOT/src/printer" -c "$ROOT/src/printer/excluded_one.cpp" -o "$ROOT/obj/printer/excluded_one.o"
    printf 'target_compile_definitions(${COMPONENT_LIB} PRIVATE\n    HELIX_HAS_CAMERA=0)\n' > "$ROOT/CMakeLists.txt"
    printf 'max-edges: 0\n' > "$ROOT/link_baseline.txt"
}

@test "--link fails a qualified call the firmware compiles" {
    build_qualified_fixture 'int unguarded() { return Tracker::load(); }'
    run_link_gate
    [ "$status" -eq 1 ]
    contains "Tracker::load" "$output"
}

@test "--link gives no verdict when a source is newer than its object" {
    build_link_fixture 'return only_excluded_defines();'
    touch -t 200001010000 "$ROOT/obj/printer/compiled.o"
    run_link_gate
    [ "$status" -eq 2 ]
    contains "older than" "$output"
    contains "src/printer/compiled.cpp" "$output"
}
