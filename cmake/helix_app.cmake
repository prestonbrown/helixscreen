# SPDX-License-Identifier: GPL-3.0-or-later
#
# The app build shared by the Android and iOS apps: every library HelixScreen links,
# the source selection, and the `main` target with the defines, includes and
# precompiled header both apps compile with. Neither app builds through the
# Makefile. The including CMakeLists.txt sets, before include():
#   PROJECT_ROOT    the repository root
#   HELIX_APP_KIND  "shared" (Android loads libmain.so) or "bundle" (an iOS .app)
# and optionally HELIX_SDL2_TARGET, the SDL2 target to link (default SDL2, the
# shared library; an iOS app, which loads no bundled dylib, names SDL2-static),
# and afterwards adds its platform define, HELIX_BINARY_VARIANT, its own libraries
# and anything else only that platform builds. It may also set
# HELIX_APP_REPLACED_SOURCES before include(): paths under src/ that the platform
# replaces with its own implementation, left out of the shared source list.

if(NOT PROJECT_ROOT OR NOT HELIX_APP_KIND MATCHES "^(shared|bundle)$")
    message(FATAL_ERROR "set PROJECT_ROOT and HELIX_APP_KIND (shared|bundle) before including helix_app.cmake")
endif()

# Every config but Debug is a release build, as every cross target in mk/cross.mk
# is: XML hot reload defaults off, the theme token table is on, and LVGL's style
# asserts are off. AGP builds its release buildType as RelWithDebInfo, so this
# names the one config it excludes rather than the ones it includes. lv_conf.h
# derives LV_USE_ASSERT_STYLE from it and lv_style_t has a sentinel member only
# under that assert, so the define is set here at directory scope, ahead of
# every target: two targets that disagree about it disagree about the layout of
# every style they share, and nothing at link time notices.
add_compile_definitions($<$<NOT:$<CONFIG:Debug>>:HELIX_RELEASE_BUILD>)

# CI's debug app build is a compile check that nobody attaches a debugger to, and its
# DWARF is most of what that job's ccache has to store.
if(HELIX_NO_DEBUG_INFO)
    add_compile_options(-g0)
endif()

# ============================================================================
# SDL2
# ============================================================================
set(SDL2_DIR "${PROJECT_ROOT}/lib/sdl2")
add_subdirectory(${SDL2_DIR} SDL2)
if(NOT HELIX_SDL2_TARGET)
    set(HELIX_SDL2_TARGET SDL2)
endif()

# ============================================================================
# spdlog (header-only)
# ============================================================================
set(SPDLOG_DIR "${PROJECT_ROOT}/lib/spdlog")
# Just add include path, no build needed

# ============================================================================
# libhv (static library)
# ============================================================================
set(LIBHV_DIR "${PROJECT_ROOT}/lib/libhv")
# libhv's own CMakeLists.txt, configured without TLS: an app reaches HTTPS through
# the platform's own stack.
set(WITH_OPENSSL OFF CACHE BOOL "" FORCE)
set(WITH_NGHTTP2 OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)

# libhv's CMakeLists writes its generated hconfig.h (and the include/hv copies)
# into its own SOURCE directory, the same files the desktop build's ./configure
# writes with WITH_OPENSSL on. Configuring it in place makes the two builds
# overwrite each other's config, and an app build that follows a native one
# compiles libhv's OpenSSL backend against headers its SDK does not have.
# Configure a staging directory instead: every libhv entry is a symlink back to
# the real tree except hconfig.h and include/, which are generated here, so the
# source tree is read but never written and edits still show up live.
set(LIBHV_STAGE_DIR "${CMAKE_CURRENT_BINARY_DIR}/libhv-src")
file(MAKE_DIRECTORY "${LIBHV_STAGE_DIR}")
file(GLOB _libhv_entries RELATIVE "${LIBHV_DIR}" "${LIBHV_DIR}/*")
foreach(_entry IN LISTS _libhv_entries)
    if(_entry STREQUAL "hconfig.h" OR _entry STREQUAL "include")
        continue()
    endif()
    file(REMOVE "${LIBHV_STAGE_DIR}/${_entry}")
    file(CREATE_LINK "${LIBHV_DIR}/${_entry}" "${LIBHV_STAGE_DIR}/${_entry}" SYMBOLIC)
endforeach()
add_subdirectory(${LIBHV_STAGE_DIR} libhv)

# ============================================================================
# libyuv (static) — the timelapse player's YUV scale + convert
# ============================================================================
# Its own CMakeLists picks the per-ABI SIMD files and their -march flags (NEON on
# armeabi-v7a, NEON/SVE/SME on arm64 with runtime dispatch). EXCLUDE_FROM_ALL
# builds only the static `yuv` target main links, none of its tools.
set(LIBYUV_DIR "${PROJECT_ROOT}/lib/libyuv")
set(LIBYUV_DISABLE_JPEG ON CACHE BOOL "" FORCE)
add_subdirectory(${LIBYUV_DIR} libyuv EXCLUDE_FROM_ALL)

# ============================================================================
# LVGL (static library from source globs)
# ============================================================================
file(GLOB_RECURSE LVGL_SOURCES "${PROJECT_ROOT}/lib/lvgl/src/*.c")
# Also include the C++ thorvg sources
file(GLOB_RECURSE LVGL_CXX_SOURCES "${PROJECT_ROOT}/lib/lvgl/src/*.cpp")

# Exclude XML and expat sources from LVGL — those are now in lib/helix-xml
list(FILTER LVGL_SOURCES EXCLUDE REGEX ".*/xml/.*\\.c$")
list(FILTER LVGL_SOURCES EXCLUDE REGEX ".*/libs/expat/.*\\.c$")

add_library(lvgl STATIC ${LVGL_SOURCES} ${LVGL_CXX_SOURCES})
target_include_directories(lvgl PUBLIC
    "${PROJECT_ROOT}"              # For lv_conf.h at project root
    "${PROJECT_ROOT}/include"      # For lvgl_assert_handler.h
    "${PROJECT_ROOT}/lib/lvgl"     # For lvgl.h
    "${PROJECT_ROOT}/lib/lvgl/src" # For <misc/lv_types.h> etc. — helix-xml's
                                   # public headers include LVGL this way, so
                                   # it must be PUBLIC, not private to lvgl.
                                   # Mirrors -isystem $(LVGL_DIR)/src in LVGL_INC.
)
target_compile_definitions(lvgl PUBLIC LV_CONF_INCLUDE_SIMPLE HELIX_DISPLAY_SDL)
# LVGL's SDL driver needs SDL headers
target_link_libraries(lvgl PUBLIC ${HELIX_SDL2_TARGET})

# ============================================================================
# Helix XML engine (extracted from LVGL, with our patches baked in)
# ============================================================================
set(HELIX_XML_DIR "${PROJECT_ROOT}/lib/helix-xml")
file(GLOB HELIX_XML_SOURCES
    "${HELIX_XML_DIR}/src/xml/*.c"
    "${HELIX_XML_DIR}/src/xml/parsers/*.c"
    "${HELIX_XML_DIR}/src/libs/expat/*.c"
)
add_library(helix_xml STATIC ${HELIX_XML_SOURCES})
target_include_directories(helix_xml PUBLIC
    "${HELIX_XML_DIR}"             # For helix_xml.h
    "${HELIX_XML_DIR}/src"         # For xml/*.h internal headers
)
target_include_directories(helix_xml PRIVATE
    "${PROJECT_ROOT}"              # For lv_conf.h
    "${PROJECT_ROOT}/include"      # For lvgl_assert_handler.h
)
# lib/lvgl and lib/lvgl/src arrive transitively as PUBLIC includes of the lvgl
# target linked below — helix-xml's own headers need them, so they cannot be
# private here.
target_compile_definitions(helix_xml PUBLIC LV_CONF_INCLUDE_SIMPLE)
target_link_libraries(helix_xml PUBLIC lvgl)

# ============================================================================
# lv_markdown (static library)
# ============================================================================
set(LV_MARKDOWN_DIR "${PROJECT_ROOT}/lib/lv_markdown")
file(GLOB LV_MARKDOWN_SOURCES
    "${LV_MARKDOWN_DIR}/src/*.c"
    "${LV_MARKDOWN_DIR}/deps/md4c/md4c.c"
)
add_library(lv_markdown STATIC ${LV_MARKDOWN_SOURCES})
target_include_directories(lv_markdown PUBLIC
    "${LV_MARKDOWN_DIR}/src"
    "${LV_MARKDOWN_DIR}/deps/md4c"
    "${PROJECT_ROOT}"
    "${PROJECT_ROOT}/include"          # For lvgl_assert_handler.h
    "${PROJECT_ROOT}/lib/lvgl"
)
target_compile_definitions(lv_markdown PUBLIC LV_CONF_INCLUDE_SIMPLE)

# ============================================================================
# HelixScreen main library
# ============================================================================
# CONFIGURE_DEPENDS re-globs on every build, so an incremental build picks up a
# new source file instead of linking without it.
file(GLOB_RECURSE HELIX_SOURCES CONFIGURE_DEPENDS "${PROJECT_ROOT}/src/*.cpp")

# Exclude files an app never runs
list(FILTER HELIX_SOURCES EXCLUDE REGEX ".*/test_.*\\.cpp$")
list(FILTER HELIX_SOURCES EXCLUDE REGEX ".*/helix_splash\\.cpp$")
list(FILTER HELIX_SOURCES EXCLUDE REGEX ".*/helix_watchdog\\.cpp$")
# helix-verify's own main(); the installer runs that binary, the app never does.
list(FILTER HELIX_SOURCES EXCLUDE REGEX ".*/helix_verify_main\\.cpp$")
list(FILTER HELIX_SOURCES EXCLUDE REGEX ".*/bluetooth/.*\\.cpp$")
# Remote-control subsystem (helixctl server + folded REPL client) is dev/test-only.
# The Makefile ships it just for PLATFORM_TARGET=native (ENABLE_REMOTE_CONTROL); an app
# never defines HELIX_ENABLE_REMOTE_CONTROL, so every call site is #ifdef'd out and these
# translation units are dead weight — remote_client.cpp additionally needs lib/linenoise.
list(FILTER HELIX_SOURCES EXCLUDE REGEX ".*/remote/.*\\.cpp$")
# PCM piped to a rootfs aplay exists for K1-family boards only (HELIX_HAS_PCM_PIPE,
# which no app defines), and an app cannot spawn aplay.
list(FILTER HELIX_SOURCES EXCLUDE REGEX ".*/sound/pcm_pipe_sound_backend\\.cpp$")
# The timelapse player decodes with the platform's codec
# (src/print/timelapse_frame_source_android.cpp), never an ffmpeg child.
list(FILTER HELIX_SOURCES EXCLUDE REGEX ".*/print/timelapse_frame_source_ffmpeg\\.cpp$")
# Mock backends build only where HELIX_ENABLE_MOCKS is defined (Debug, below): the
# same files the Makefile drops when ENABLE_MOCKS is off.
if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
    list(FILTER HELIX_SOURCES EXCLUDE REGEX ".*/(mock|network|platform/usb)/[^/]*_mock[^/]*\\.cpp$")
    list(FILTER HELIX_SOURCES EXCLUDE REGEX ".*/printer/ams_backend_mock[^/]*\\.cpp$")
    list(FILTER HELIX_SOURCES EXCLUDE REGEX ".*/mock/moonraker_api_mock\\.cpp$")
    list(FILTER HELIX_SOURCES EXCLUDE REGEX ".*/diagnostics/mock_performance_source\\.cpp$")
endif()

# Sources the platform replaces with its own (HELIX_APP_REPLACED_SOURCES).
foreach(_replaced IN LISTS HELIX_APP_REPLACED_SOURCES)
    if(NOT EXISTS "${PROJECT_ROOT}/${_replaced}")
        message(FATAL_ERROR "HELIX_APP_REPLACED_SOURCES names ${_replaced}, which does not exist")
    endif()
    list(REMOVE_ITEM HELIX_SOURCES "${PROJECT_ROOT}/${_replaced}")
endforeach()

# Also exclude Objective-C++ files (.mm) - they're macOS only
# (CMake won't glob them with *.cpp anyway, but be explicit)

# Glob font sources
file(GLOB FONT_SOURCES CONFIGURE_DEPENDS "${PROJECT_ROOT}/assets/fonts/*.c")

# Glob generated translation source
file(GLOB TRANS_SOURCES CONFIGURE_DEPENDS "${PROJECT_ROOT}/src/generated/*.c")

# Quirc QR decoder library (vendored)
file(GLOB QUIRC_SOURCES "${PROJECT_ROOT}/lib/quirc/lib/*.c")

# Monocypher (vendored): BLAKE2b + Ed25519 for release manifest signatures
file(GLOB MONOCYPHER_SOURCES "${PROJECT_ROOT}/lib/monocypher/*.c")

# Lua 5.4 for the plugin runtime, built as the Makefile's LUA_SRCS: compiled as
# C++ so a Lua error unwinds as an exception and a binding's destructors run, and
# without the io, os, package and debug libraries, which keeps them out of every
# plugin's reach. A library of its own because main's precompiled header would
# otherwise be forced into these sources.
set(LUA_DIR "${PROJECT_ROOT}/lib/lua")
file(GLOB LUA_SOURCES "${LUA_DIR}/*.c")
foreach(_excluded lua.c onelua.c ltests.c linit.c liolib.c loslib.c loadlib.c ldblib.c)
    list(REMOVE_ITEM LUA_SOURCES "${LUA_DIR}/${_excluded}")
endforeach()
set_source_files_properties(${LUA_SOURCES} PROPERTIES LANGUAGE CXX)
add_library(lua STATIC ${LUA_SOURCES})
target_compile_options(lua PRIVATE -std=c++17 -w)

# ML-DSA-87 (mldsa-native) and SLH-DSA-SHAKE-128f (slhdsa-c): the post-quantum signatures on
# release manifests, the Makefile's PQ_SRCS. A library of its own so mldsa-native's options
# header reaches only these sources.
add_library(pq_verify STATIC
    "${PROJECT_ROOT}/lib/mldsa-native/mldsa/mldsa_native.c"
    "${PROJECT_ROOT}/lib/slhdsa-c/slh_dsa.c"
    "${PROJECT_ROOT}/lib/slhdsa-c/slh_shake.c"
    "${PROJECT_ROOT}/lib/slhdsa-c/sha3_api.c"
    "${PROJECT_ROOT}/lib/slhdsa-c/sha3_f1600.c")
target_compile_definitions(pq_verify PRIVATE
    "MLD_CONFIG_FILE=\"mldsa-native/helix_mldsa_config.h\"")
target_include_directories(pq_verify PRIVATE "${PROJECT_ROOT}/lib")
target_compile_options(pq_verify PRIVATE -w)

set(HELIX_APP_SOURCES ${HELIX_SOURCES} ${FONT_SOURCES} ${TRANS_SOURCES} ${QUIRC_SOURCES} ${MONOCYPHER_SOURCES})
if(HELIX_APP_KIND STREQUAL "shared")
    add_library(main SHARED ${HELIX_APP_SOURCES})
else()
    add_executable(main MACOSX_BUNDLE ${HELIX_APP_SOURCES})
endif()

# Generated git-hash header, required by src/core/helix_version.cpp. An app
# build never runs the Makefile, so run the Makefile's own generator from here rather
# than reimplementing it: the header's format and its only-rewrite-on-change
# behaviour then have exactly one author. BUILD_DIR points at the CMake binary
# dir so `make clean` and a Gradle build cannot pull the header out from under
# each other, and that dir is searched ahead of ${PROJECT_ROOT}/build/generated
# below, or a Makefile build's leftover copy would supply a hash from whenever
# that build last ran. Configure-time only: the hash goes stale until the next
# reconfigure, which is what "android-dev" used to say outright.
set(HELIX_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env "BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            bash "${PROJECT_ROOT}/scripts/gen-git-hash.sh"
    WORKING_DIRECTORY "${PROJECT_ROOT}"
    RESULT_VARIABLE GIT_HASH_RESULT
)
if(NOT GIT_HASH_RESULT EQUAL 0)
    message(FATAL_ERROR "gen-git-hash.sh failed (${GIT_HASH_RESULT}); "
                        "src/core/helix_version.cpp cannot compile without it")
endif()

# Generated table of every static name in ui_xml, included by src/ui/ui_tap_audit.cpp.
# The Makefile's own generator again, as a build-time command so an edited XML file
# regenerates it; listing the output in main's sources makes every compile wait for it.
# The script rewrites the file only when its content changes, so an unchanged table
# triggers no recompile.
file(GLOB_RECURSE HELIX_UI_XML_FILES CONFIGURE_DEPENDS "${PROJECT_ROOT}/ui_xml/*.xml")
set(HELIX_XML_NAMES_INC "${HELIX_GENERATED_DIR}/xml_static_names.inc")
add_custom_command(
    OUTPUT "${HELIX_XML_NAMES_INC}"
    COMMAND "${CMAKE_COMMAND}" -E env "BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            bash "${PROJECT_ROOT}/scripts/gen-xml-names.sh"
    WORKING_DIRECTORY "${PROJECT_ROOT}"
    DEPENDS ${HELIX_UI_XML_FILES} "${PROJECT_ROOT}/scripts/gen-xml-names.sh"
    COMMENT "Generating xml_static_names.inc"
    VERBATIM
)
set_source_files_properties("${HELIX_XML_NAMES_INC}" PROPERTIES HEADER_FILE_ONLY TRUE GENERATED TRUE)
target_sources(main PRIVATE "${HELIX_XML_NAMES_INC}")

target_include_directories(main PRIVATE
    "${HELIX_GENERATED_DIR}"            # For helix_git_hash.h (generated above)
    "${PROJECT_ROOT}/include"
    "${PROJECT_ROOT}"
    "${PROJECT_ROOT}/lib"                   # For lvgl/lvgl.h, spdlog/spdlog.h etc.
    "${PROJECT_ROOT}/lib/lvgl"              # For direct lvgl includes
    "${PROJECT_ROOT}/lib/lvgl/src"          # For drivers/sdl/lv_sdl_window.h etc.
    "${LIBHV_STAGE_DIR}/include"            # Android's own generated hv/hconfig.h
    "${LIBHV_STAGE_DIR}/cpputil"            # For json.hpp (nlohmann)
    "${LIBHV_STAGE_DIR}"                    # For hv/ includes
    "${PROJECT_ROOT}/lib/spdlog/include"
    "${PROJECT_ROOT}/lib/stb" # For stb_image.h
    "${PROJECT_ROOT}/lib/glm"
    "${PROJECT_ROOT}/lib/lv_markdown/src"
    "${PROJECT_ROOT}/lib/lv_markdown/deps/md4c"
    "${PROJECT_ROOT}/lib/mdns"
    "${PROJECT_ROOT}/lib/quirc/lib"
    "${PROJECT_ROOT}/lib/monocypher"
    "${LIBYUV_DIR}/include"
    "${PROJECT_ROOT}/lib/cpp-terminal/include"
    "${PROJECT_ROOT}/assets/fonts"
    "${PROJECT_ROOT}/src/generated"
    "${PROJECT_ROOT}/build/generated"   # For contributors.h (from gen-contributors.sh)
    "${PROJECT_ROOT}/lib/helix-xml"     # For helix_xml.h
    "${PROJECT_ROOT}/lib/helix-xml/src" # For xml/*.h internal headers
)

# Read version from VERSION.txt
file(READ "${PROJECT_ROOT}/VERSION.txt" HELIX_VERSION)
string(STRIP "${HELIX_VERSION}" HELIX_VERSION)
# The numeric fields come from the version's core triple only, with a prerelease
# or build suffix cut off first, so each reaches its translation unit as a plain
# number. docs_url() in helix_version.h builds the versioned documentation path
# from HELIX_VERSION_MAJOR and HELIX_VERSION_MINOR. Mirrors the
# HELIX_VERSION_CORE rule in the top-level Makefile.
string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)" _helix_version_core "${HELIX_VERSION}")
if(NOT _helix_version_core)
    message(FATAL_ERROR "VERSION.txt does not start with a MAJOR.MINOR.PATCH triple: '${HELIX_VERSION}'")
endif()
set(HELIX_VERSION_MAJOR "${CMAKE_MATCH_1}")
set(HELIX_VERSION_MINOR "${CMAKE_MATCH_2}")
set(HELIX_VERSION_PATCH "${CMAKE_MATCH_3}")

# Diagnostic uploads (prestonbrown/helixscreen#1410): an app's counterpart of the
# Makefile's ENABLE_DIAGNOSTIC_UPLOADS. Off for a plain build; each app's packaging
# turns it on for release-signed builds (Android: build.gradle, and -PhelixDiagUploads
# for a dev APK). An app has no environment to carry the HELIX_DIAGNOSTIC_UPLOADS
# runtime opt-in.
option(HELIX_DIAGNOSTIC_UPLOADS "Mark this build as allowed to upload diagnostics" OFF)

target_compile_definitions(main PRIVATE
    HELIX_DISPLAY_SDL
    HELIX_HAS_SOUND
    HELIX_HAS_TRACKER
    # Feature gates keep their defaults from include/helix_features.h, which
    # lvgl_pch.h brings into every source; only the ones this app changes are
    # listed. The Belt Tension panel reads Klipper's /tmp results, so it needs
    # the screen co-located with Klipper.
    HELIX_HAS_BELT_TUNER=0
    # An app has no shell of its own to offer.
    HELIX_HAS_HOST_TERMINAL=0
    # FONT_SOURCES above globs every face under assets/fonts/*.c with no tier
    # filtering, so every tier is linked.
    HELIX_MAX_FONT_TIER=6
    # The Makefile's ENABLE_SCREENSAVER default; idle handling already
    # covers the device's own panel sleep.
    HELIX_ENABLE_SCREENSAVER
    $<$<CONFIG:Debug>:HELIX_ENABLE_MOCKS>
    $<$<BOOL:${HELIX_DIAGNOSTIC_UPLOADS}>:HELIX_ENABLE_DIAGNOSTIC_UPLOADS>
    LV_CONF_INCLUDE_SIMPLE
    HELIX_VERSION="${HELIX_VERSION}"
    HELIX_VERSION_MAJOR=${HELIX_VERSION_MAJOR}
    HELIX_VERSION_MINOR=${HELIX_VERSION_MINOR}
    HELIX_VERSION_PATCH=${HELIX_VERSION_PATCH}
)

target_compile_options(main PRIVATE
    $<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-std=c++17>
    -Wall
    -Wno-unused-function
)

# Use the same forced-include header as the Makefile build: lvgl.h, helix_xml.h
# and common STL headers in every TU. spdlog and json stay out of that header so
# the Makefile build parses them only where a source includes them; a PCH parses
# them once, so here they are listed beside it. A generator expression ends at
# its first '>', so the bracketed name closes with $<ANGLE-R>.
target_precompile_headers(main PRIVATE
    "$<$<COMPILE_LANGUAGE:CXX>:${PROJECT_ROOT}/include/lvgl_pch.h>"
    "$<$<COMPILE_LANGUAGE:CXX>:<spdlog/spdlog.h$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:\"hv/json.hpp\">"
)
# A PCH that records its inputs' mtimes differs on every checkout, so ccache
# could never reuse an object compiled against it.
target_compile_options(main PRIVATE
    "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-Xclang -fno-pch-timestamp>"
)

# Large-file support on 32-bit ABIs (Android armeabi-v7a), mirroring the per-object
# -D_FILE_OFFSET_BITS=64 in mk/rules.mk: bionic's LP32 off_t is 32-bit, so the
# G-code reader's fseeko/ftello and helix_fs's stat() fail on a file past 2 GB.
# The define must precede every system header, and the precompiled header has
# already latched off_t, so these sources skip the PCH and force-include it as
# plain source instead, as the Makefile build does. 64-bit ABIs are unaffected.
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(HELIX_LFS_SOURCES
        "${PROJECT_ROOT}/src/rendering/gcode_data_source.cpp"
        "${PROJECT_ROOT}/src/core/text_io.cpp"
        "${PROJECT_ROOT}/src/core/helix_fs.cpp"
    )
    set_source_files_properties(${HELIX_LFS_SOURCES} PROPERTIES
        SKIP_PRECOMPILE_HEADERS ON
        COMPILE_DEFINITIONS _FILE_OFFSET_BITS=64
        COMPILE_OPTIONS "-include;${PROJECT_ROOT}/include/lvgl_pch.h"
    )
endif()

# Libraries every app links; each platform adds its own after the include.
target_link_libraries(main
    ${HELIX_SDL2_TARGET}
    lvgl
    helix_xml
    lv_markdown
    lua
    pq_verify
    hv_static
    yuv
)
