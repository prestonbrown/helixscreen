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

@test "the Android build force-includes the header that holds every gate default" {
  sed -n '/^target_precompile_headers(main PRIVATE$/,/^)/p' "$CMAKE" | grep -qE '/include/lvgl_pch\.h>"$'
  grep -qE '^#include "helix_features\.h"$' include/lvgl_pch.h
}

@test "the Android app keeps every network-reachable vendor filament system" {
  for g in HELIX_HAS_CFS HELIX_HAS_IFS HELIX_HAS_ACE HELIX_HAS_QIDI HELIX_HAS_SNAPMAKER; do
    keeps_gate "$g"
  done
}

@test "the Android app keeps label printing" {
  keeps_gate HELIX_HAS_LABEL_PRINTER
}

@test "the Android app builds the screensavers" {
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

@test "the Android app builds the Lua plugin runtime from the Makefile's Lua sources" {
  keeps_gate HELIX_HAS_PLUGINS
  grep -qE '^add_library\(lua STATIC \$\{LUA_SOURCES\}\)' "$CMAKE"
  grep -qE '^set_source_files_properties\(\$\{LUA_SOURCES\} PROPERTIES LANGUAGE CXX\)' "$CMAKE"
  # main links the interpreter
  sed -n '/^target_link_libraries(main$/,/^)/p' "$CMAKE" | grep -qE '^[[:space:]]+lua$'
  # Same exclusions as the Makefile, so the io/os/package/debug libraries stay out.
  make_excl=$(sed -nE 's/^LUA_EXCLUDED := //p' Makefile | tr ' ' '\n' | sort)
  cmake_excl=$(sed -nE 's/^foreach\(_excluded (.*)\)$/\1/p' "$CMAKE" | tr ' ' '\n' | sort)
  [ -n "$make_excl" ]
  [ "$make_excl" = "$cmake_excl" ]
}

@test "the APK leaves out the same mock-only asset trees as the Linux packages" {
  # Two hand-kept lists of one rule: mk/cross.mk RELEASE_ASSETS_EXCLUDE and
  # build.gradle mockOnlyAssets (which both copyAssets and MANIFEST.txt honour).
  make_excl=$(sed -nE 's/^RELEASE_ASSETS_EXCLUDE := //p' mk/cross.mk | tr ' ' '\n' | sed 's|^assets/||' | sort)
  gradle_excl=$(sed -nE "s/^def mockOnlyAssets = \[(.*)\]$/\1/p" android/app/build.gradle | tr -d "' " | tr ',' '\n' | sort)
  [ -n "$make_excl" ]
  [ "$make_excl" = "$gradle_excl" ]
}

@test "the APK leaves out every compiled font source" {
  # The fonts/*.c arrays are linked into libmain.so through CMake's FONT_SOURCES
  # glob; the glob exclusion in copyAssets keeps any new one out of the APK too.
  grep -qE '^file\(GLOB FONT_SOURCES (CONFIGURE_DEPENDS )?"\$\{PROJECT_ROOT\}/assets/fonts/\*\.c"\)$' "$CMAKE"
  grep -qE "^def compiledFontSources = 'fonts/\*\.c'$" android/app/build.gradle
  sed -n "/^task copyAssets/,/^}/p" android/app/build.gradle | grep -qE '^[[:space:]]+exclude compiledFontSources$'
  # Nothing reads a font C source at runtime: the only runtime font loader takes
  # the binary faces under fonts/cjk/.
  ! grep -rnE '"[^"]*fonts/[^"]*\.c"' src include
}

@test "the Android release build compiles no source the Makefile builds only with mocks" {
  # Two hand-kept copies of one rule: the Makefile's ENABLE_MOCKS=no filter and the
  # CMake one outside Debug, where HELIX_ENABLE_MOCKS is not defined and a mock
  # source does not compile. This runs CMake's own HELIX_SOURCES selection.
  command -v cmake >/dev/null || { echo "cmake is not installed"; return 1; }
  local d="$BATS_TEST_TMPDIR" root="$PWD"
  # uutils' sort and comm disagree on order under a UTF-8 locale; byte order is the same for both.
  local LC_ALL=C
  export LC_ALL
  srcs() { scratch_make -s OBJ_DIR="$d/obj" ENABLE_MOCKS="$1" print-var-APP_SRCS | tr ' ' '\n' | sort; }
  srcs yes >"$d/on"
  srcs no >"$d/off"
  comm -23 "$d/on" "$d/off" >"$d/mock_only"
  [ -s "$d/mock_only" ] || { echo "the Makefile drops no source with mocks off"; return 1; }

  {
    echo "set(PROJECT_ROOT \"$root\")"
    echo 'set(CMAKE_BUILD_TYPE Release)'
    # CONFIGURE_DEPENDS only re-globs at build time, and script mode refuses it.
    sed -n '/^file(GLOB_RECURSE HELIX_SOURCES /,/^file(GLOB FONT_SOURCES /p' "$CMAKE" | sed '$d; s/ CONFIGURE_DEPENDS//'
    echo 'list(JOIN HELIX_SOURCES "\n" _out)'
    echo "file(WRITE \"$d/android\" \"\${_out}\\n\")"
  } >"$d/select.cmake"
  cmake -P "$d/select.cmake"
  sed "s|^$root/||" "$d/android" | sort >"$d/android_rel"
  [ "$(wc -l <"$d/android_rel")" -gt 1000 ] || { echo "CMake selected too few sources: $(wc -l <"$d/android_rel")"; return 1; }

  leaked=$(comm -12 "$d/mock_only" "$d/android_rel")
  [ -z "$leaked" ] || { echo "Android release compiles mock-only sources:"; echo "$leaked"; return 1; }
}
