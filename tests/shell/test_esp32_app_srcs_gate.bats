#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_esp32_app_srcs.py — the ESP32 firmware app_srcs
# manifest drift gate.
#
# The firmware compiles a hand-maintained SUBSET of src/ (the "v1 Core+AMS cut":
# camera, label printer, gcode/bed-mesh 3D, plugins, timelapse viewer,
# screensaver, calibration, sound, mocks, and the concrete libhv client are all
# gated off). The list was generated once from the native-audit 491-file
# Xtensa-compile manifest and has drifted twice since — ams_endless_spool.cpp
# and toolhead_homing.cpp both landed in main without making app_srcs.txt, and
# the firmware link broke ~25 min into esp32-build CI.
#
# Curation is unavoidable for a subset build; the gate's job is to make the
# drift loud at quality-check / PR time. Every src/**/*.{cpp,c} must be in
# app_srcs.txt (compile it) OR app_srcs_excluded.txt (don't).
#
# These tests pin both halves. The catch half is the whole point — a new file
# that nobody decided on must fail, and so must a manifest line that CMake would
# silently drop (the gate is only as good as its agreement with the CMake
# REGEX "^[^#].*\.(cpp|c)$" that actually consumes the file). The quiet half
# matters equally: a gate that fired on files the manifest legitimately excludes
# would be noise on every firmware commit and would get switched off, defeating
# the purpose.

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

# the catch half

@test "flags a src/ file in neither manifest nor exclusions (the drift case)" {
    run_gate
    [ "$status" -eq 1 ]
    contains "secretly_new.cpp" "$output"
    contains "app_srcs.txt" "$output"
    [[ "$output" == *"app_srcs_excluded.txt"* ]]
}

# manifest/exclusion overlap (the E3 class)

@test "flags a file listed in BOTH the manifest and the exclusions" {
    decide_all
    printf 'src/printer/excluded_one.cpp  # reason\nsrc/printer/compiled.cpp  # also excluded?!\nsrc/camera/  # whole dir\n' \
        > "$ROOT/excluded.txt"
    run_gate
    [ "$status" -eq 1 ]
    contains "BOTH app_srcs.txt and app_srcs_excluded.txt" "$output"
    [[ "$output" == *"src/printer/compiled.cpp"* ]]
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

@test "passes when every src/ file is in the manifest or exclusions" {
    # decide the new file: add it to the manifest
    decide_all
    run_gate
    [ "$status" -eq 0 ]
    [[ "$output" == *"OK"* ]]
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
