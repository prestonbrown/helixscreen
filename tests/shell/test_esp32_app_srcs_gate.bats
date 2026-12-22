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

# CMake-consumability
#
# components/helixapp/app_srcs.cmake reads the manifest: a line holding one
# .cpp/.c path, with optional surrounding whitespace and an optional trailing
# '# comment', is compiled; '#' lines are comments. The gate parses the same
# way, so it never blesses a line CMake drops and never rejects one CMake keeps.

READER="firmware/helixscreen-esp32/components/helixapp/app_srcs.cmake"

# The paths CMake's own reader takes from a manifest, one per line.
cmake_reads() {
    command -v cmake >/dev/null || skip "cmake is not installed"
    cat > "$BATS_TEST_TMPDIR/read.cmake" <<CMAKE
include("$PWD/$READER")
helix_read_app_srcs("$1" out)
foreach(p IN LISTS out)
    message("\${p}")
endforeach()
CMAKE
    cmake -P "$BATS_TEST_TMPDIR/read.cmake" 2>&1
}

# exclusion rot (the E2 class)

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

# the quiet half

@test "flags each call that aborts a firmware built without exceptions" {
    decide_all
    cat > "$ROOT/src/printer/compiled.cpp" <<'CPP'
int a = j.value("speed", 0);
auto b = j.at("name");
auto c = json::parse(text);
int d = std::stoi(s);
float e = std::any_cast<float>(value);
CPP
    run_gate
    [ "$status" -eq 1 ]
    contains "src/printer/compiled.cpp:1: json .value" "$output"
    contains "src/printer/compiled.cpp:2: json .at" "$output"
    contains "src/printer/compiled.cpp:3: one-argument json::parse" "$output"
    contains "src/printer/compiled.cpp:4: std::sto*" "$output"
    contains "src/printer/compiled.cpp:5: value-form std::any_cast" "$output"
}

@test "the non-throwing forms, comments and excluded files pass the aborting-call check" {
    decide_all
    cat > "$ROOT/src/printer/compiled.cpp" <<'CPP'
auto c = json::parse(text, nullptr, false);
const float* e = std::any_cast<float>(&value);
auto o = maybe.value();
// j.value("speed", 0) would throw here
CPP
    printf 'int d = std::stoi(s);\n' > "$ROOT/src/printer/excluded_one.cpp"
    run_gate
    [ "$status" -eq 0 ]
}

@test "flags try, catch and throw in a firmware-compiled file" {
    decide_all
    cat > "$ROOT/src/printer/compiled.cpp" <<'CPP'
void f() {
    try {
        g();
    } catch (const std::exception& e) {
        throw std::runtime_error("x");
    }
}
CPP
    run_gate
    [ "$status" -eq 1 ]
    contains "src/printer/compiled.cpp:2: try" "$output"
    contains "src/printer/compiled.cpp:4: catch" "$output"
    contains "src/printer/compiled.cpp:5: throw" "$output"
    contains "exception_policy.h" "$output"
}

@test "a desktop-only net inside __cpp_exceptions passes; its #else branch is checked" {
    decide_all
    cat > "$ROOT/src/printer/compiled.cpp" <<'CPP'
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
#else
    try {
#endif
CPP
    run_gate
    [ "$status" -eq 1 ]
    contains "src/printer/compiled.cpp:12: try" "$output"
    lacks "compiled.cpp:2:" "$output"
    lacks "compiled.cpp:10:" "$output"
}

@test "passes when every src/ file is in the manifest or exclusions" {
    # decide the new file: add it to the manifest
    decide_all
    run_gate
    [ "$status" -eq 0 ]
    [[ "$output" == *"OK"* ]]
}

# the failure message (the E5 class)

# the seed tooling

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

EDGE="src/printer/compiled.cpp -> src/printer/excluded_one.cpp  only_excluded_defines"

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

@test "--link: a firmware source that only mentions the name and its class does not stub it" {
    printf 'struct SoundMgr { static int start(); };\n' > "$ROOT/src/printer/excluded_one.h"
    printf '#include "excluded_one.h"\nint caller() { return SoundMgr::start(); }\n' \
        > "$ROOT/src/printer/compiled.cpp"
    printf '#include "excluded_one.h"\nint SoundMgr::start() { return 1; }\n' \
        > "$ROOT/src/printer/excluded_one.cpp"
    mkdir -p "$ROOT/obj/printer" "$ROOT/fwroot"
    c++ -I"$ROOT/src/printer" -c "$ROOT/src/printer/compiled.cpp" -o "$ROOT/obj/printer/compiled.o"
    c++ -I"$ROOT/src/printer" -c "$ROOT/src/printer/excluded_one.cpp" \
        -o "$ROOT/obj/printer/excluded_one.o"
    printf 'max-edges: 0\n' > "$ROOT/link_baseline.txt"
    # Both words appear, and Other::start has a body, but nothing defines SoundMgr::start.
    printf '// SoundMgr is not built here\nstruct Other { int start(); };\nint Other::start() { return SoundMgr::start(); }\n' \
        > "$ROOT/fwroot/stubs.cpp"
    run_link_gate
    [ "$status" -eq 1 ]
    contains "SoundMgr::start" "$output"
}

# The source never spells only_excluded_defines: the call comes from an inline
# in the header it includes.
build_inline_fixture() {
    printf '#pragma once\nint only_excluded_defines();\ninline int wrap() { return only_excluded_defines(); }\n' \
        > "$ROOT/src/printer/excluded_one.h"
    printf '%s\nint caller() { return wrap(); }\n%s\n' "$1" "$2" > "$ROOT/src/printer/compiled.cpp"
    c++ -DHELIX_HAS_CAMERA=1 -c "$ROOT/src/printer/compiled.cpp" -o "$ROOT/obj/printer/compiled.o"
}

# The source names the class only through a header's `using` alias.
build_alias_fixture() {
    printf '#pragma once\nstruct SoundMgr { virtual ~SoundMgr(); virtual int start(); };\nusing Snd = SoundMgr;\n' \
        > "$ROOT/src/printer/excluded_one.h"
    printf '#include "excluded_one.h"\nSoundMgr::~SoundMgr() {}\nint SoundMgr::start() { return 1; }\n' \
        > "$ROOT/src/printer/excluded_one.cpp"
    printf '#include "excluded_one.h"\n%s\nint caller() { Snd s; return s.start(); }\n%s\n' "$1" "$2" \
        > "$ROOT/src/printer/compiled.cpp"
    mkdir -p "$ROOT/obj/printer" "$ROOT/fwroot"
    c++ -DHELIX_HAS_CAMERA=1 -I"$ROOT/src/printer" -c "$ROOT/src/printer/compiled.cpp" -o "$ROOT/obj/printer/compiled.o"
    c++ -I"$ROOT/src/printer" -c "$ROOT/src/printer/excluded_one.cpp" -o "$ROOT/obj/printer/excluded_one.o"
    printf 'target_compile_definitions(${COMPONENT_LIB} PRIVATE\n    HELIX_HAS_CAMERA=0)\n' > "$ROOT/CMakeLists.txt"
    printf 'max-edges: 0\n' > "$ROOT/link_baseline.txt"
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

# TrackerModule::load behind HELIX_HAS_TRACKER beside a live std::atomic load().
build_dead_class_fixture() {
    printf 'struct Module { static int load(); };\n' > "$ROOT/src/printer/excluded_one.h"
    printf '#include "excluded_one.h"\nint Module::load() { return 7; }\n' > "$ROOT/src/printer/excluded_one.cpp"
    printf '%s\n' '#include <atomic>' "$1" 'std::atomic<int> busy;' \
        'int status() { return busy.load(); }' '#if HELIX_HAS_CAMERA' \
        'int play() { return Module::load(); }' '#endif' > "$ROOT/src/printer/compiled.cpp"
    mkdir -p "$ROOT/obj/printer" "$ROOT/fwroot"
    c++ -std=c++17 -DHELIX_HAS_CAMERA=1 -I"$ROOT/src/printer" \
        -c "$ROOT/src/printer/compiled.cpp" -o "$ROOT/obj/printer/compiled.o"
    c++ -std=c++17 -I"$ROOT/src/printer" -c "$ROOT/src/printer/excluded_one.cpp" -o "$ROOT/obj/printer/excluded_one.o"
    printf 'target_compile_definitions(${COMPONENT_LIB} PRIVATE\n    HELIX_HAS_CAMERA=0)\n' > "$ROOT/CMakeLists.txt"
    printf 'max-edges: 0\n' > "$ROOT/link_baseline.txt"
}

@test "--link gives no verdict when a source is newer than its object" {
    build_link_fixture 'return only_excluded_defines();'
    touch -t 200001010000 "$ROOT/obj/printer/compiled.o"
    run_link_gate
    [ "$status" -eq 2 ]
    contains "older than" "$output"
    contains "src/printer/compiled.cpp" "$output"
}

# the quality gate's verdict
# qc_esp32_app_srcs in a tree holding a stand-in checker whose manifest pass
# succeeds and whose --link pass exits $LINK_RC.
run_qc_gate() {
    local tree="$BATS_TEST_TMPDIR/qc" qc="$PWD/scripts/qc/esp32_app_srcs.sh"
    mkdir -p "$tree/scripts" "$tree/tmp"
    mock_command_script uname "echo ${UNAME:-Linux}"
    printf '%s\n' 'import os, sys' \
        'if "--link" in sys.argv: print("link says hello"); sys.exit(int(os.environ["LINK_RC"]))' \
        > "$tree/scripts/check_esp32_app_srcs.py"
    run bash -c 'cd "$1" && . "$2" && QC_TMP=tmp qc_esp32_app_srcs' _ "$tree" "$qc"
}

