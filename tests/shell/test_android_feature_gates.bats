#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The Android build compiles through Gradle/CMake and never reads the Makefile:
# android/app/jni/CMakeLists.txt includes cmake/helix_app.cmake, the app build it
# shares with iOS. Every feature gate's default lives in include/helix_features.h,
# which lvgl_pch.h brings into every C++ source, so the CMake files list only the
# gates an app changes. An undefined gate in `#if` is 0 and compiles the feature out
# with no error, so the header must reach Android, and a feature the app keeps
# must default on and not be turned off here.

load helpers

CMAKE="cmake/helix_app.cmake"
ANDROID_CMAKE="android/app/jni/CMakeLists.txt"
FEATURES="include/helix_features.h"

keeps_gate() {
  grep -qE "^#define $1 1$" "$FEATURES" || { echo "$1 does not default to 1 in $FEATURES"; return 1; }
  local f
  for f in "$CMAKE" "$ANDROID_CMAKE"; do
    ! grep -qE "^[[:space:]]+$1=0\b" "$f" || { echo "$f turns $1 off"; return 1; }
  done
}

@test "the Android build sees every gate default, and keeps the gates its app needs" {
    sed -n '/^target_precompile_headers(main PRIVATE$/,/^)/p' "$CMAKE" | grep -qE '/include/lvgl_pch\.h>"$'
    grep -qE '^#include "helix_features\.h"$' include/lvgl_pch.h
    # Vendor filament systems, label printing and plugins.
    for g in HELIX_HAS_CFS HELIX_HAS_IFS HELIX_HAS_ACE HELIX_HAS_QIDI HELIX_HAS_SNAPMAKER \
        HELIX_HAS_LABEL_PRINTER HELIX_HAS_PLUGINS; do
        keeps_gate "$g" || return 1
    done
    grep -qE "^[[:space:]]+HELIX_ENABLE_SCREENSAVER$" "$CMAKE"
}

@test "every non-Debug Android config is a release build, on every target" {
  # lv_conf.h derives LV_USE_ASSERT_STYLE from HELIX_RELEASE_BUILD, and that
  # assert adds a member to lv_style_t, so every target including lv_conf.h must
  # agree: one directory-scope definition, ahead of the first target, and no other.
  # The Android file reaches it by including the shared file before any target.
  local target_re='^(add_library|add_executable|add_subdirectory|ExternalProject_Add)\('
  def=$(grep -nE '^add_compile_definitions\(\$<\$<NOT:\$<CONFIG:Debug>>:HELIX_RELEASE_BUILD>\)$' "$CMAKE" | cut -d: -f1)
  [ -n "$def" ]
  first_target=$(grep -nE "$target_re" "$CMAKE" | head -1 | cut -d: -f1)
  [ "$def" -lt "$first_target" ]
  [ "$(grep -c 'HELIX_RELEASE_BUILD' "$CMAKE")" -eq "$(grep -cE '^add_compile_definitions\(.*HELIX_RELEASE_BUILD' "$CMAKE")" ]
  inc=$(grep -nE '^include\("\$\{PROJECT_ROOT\}/cmake/helix_app\.cmake"\)$' "$ANDROID_CMAKE" | cut -d: -f1)
  [ -n "$inc" ]
  android_first=$(grep -nE "$target_re" "$ANDROID_CMAKE" | head -1 | cut -d: -f1)
  [ -z "$android_first" ] || [ "$inc" -lt "$android_first" ]
  ! grep -q 'HELIX_RELEASE_BUILD' "$ANDROID_CMAKE"
}

@test "the Android app leaves out the same Lua libraries as the Makefile" {
    # The io/os/package/debug libraries stay out of the plugin runtime.
    make_excl=$(sed -nE 's/^LUA_EXCLUDED := //p' Makefile | tr ' ' '\n' | sort)
    cmake_excl=$(sed -nE 's/^foreach\(_excluded (.*)\)$/\1/p' "$CMAKE" | tr ' ' '\n' | sort)
    [ -n "$make_excl" ]
    [ "$make_excl" = "$cmake_excl" ]
}
