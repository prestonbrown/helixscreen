# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.16)

# sdkconfig.local carries real WiFi/Moonraker credentials for the Task 10
# network HIL scenario (CONFIG_HELIX_NET_HIL) and is git-ignored — never
# committed. When present, layer it on top of sdkconfig.defaults; absent by
# default so a clean checkout builds with HIL disabled and empty credentials.
set(SDKCONFIG_DEFAULTS "sdkconfig.defaults")
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.local")
    list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.local")
endif()
# A debug overlay named by the build (scripts/esp32_build_debug_heap.sh) layers on last.
if(DEFINED ENV{HELIX_SDKCONFIG_OVERLAY})
    list(APPEND SDKCONFIG_DEFAULTS "$ENV{HELIX_SDKCONFIG_OVERLAY}")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# fmt's locale support references std::locale from every object that formats a
# float, and one reference links all of libstdc++'s facets. No format string here
# uses {:L}.
idf_build_set_property(COMPILE_DEFINITIONS "FMT_USE_LOCALE=0" APPEND)
# __FILE__ is stored in the image (the subject debug registry keeps one per
# registration); repo-relative, it is the same name in ~7KB less flash.
get_filename_component(HELIX_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
idf_build_set_property(COMPILE_OPTIONS "-fmacro-prefix-map=${HELIX_REPO_ROOT}/=" APPEND)

# The app version is VERSION.txt, the same file the Makefile reads, so a firmware image
# reports the version a Linux build of the same commit does. The numeric fields come from
# the core triple, with any prerelease or build suffix cut off. helixapp and helixnet read
# these build properties; editing VERSION.txt reconfigures.
set(HELIX_VERSION_FILE "${CMAKE_CURRENT_LIST_DIR}/../../VERSION.txt")
file(STRINGS "${HELIX_VERSION_FILE}" HELIX_VERSION LIMIT_COUNT 1)
string(STRIP "${HELIX_VERSION}" HELIX_VERSION)
if(NOT HELIX_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)")
    message(FATAL_ERROR "VERSION.txt does not start with MAJOR.MINOR.PATCH: '${HELIX_VERSION}'")
endif()
idf_build_set_property(HELIX_VERSION "${HELIX_VERSION}")
idf_build_set_property(HELIX_VERSION_MAJOR "${CMAKE_MATCH_1}")
idf_build_set_property(HELIX_VERSION_MINOR "${CMAKE_MATCH_2}")
idf_build_set_property(HELIX_VERSION_PATCH "${CMAKE_MATCH_3}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${HELIX_VERSION_FILE}")

# A release build: the release workflow names the tag it packages in HELIX_RELEASE_TAG, the tag
# is VERSION.txt's, and no tracked file is modified (submodule patches aside). A release build
# fetches its asset image from the mirror (components/helixapp/asset_recovery_esp.h), as does a
# bench build that trusts a test key; any other dev build's assets are published nowhere. esp32_package_release.sh refuses to package a
# release whose build did not come out as one.
set(HELIX_IS_RELEASE_BUILD 0)
execute_process(
    COMMAND git -c safe.directory=* status --porcelain --untracked-files=no --ignore-submodules=dirty
    WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}/../..
    OUTPUT_VARIABLE HELIX_TREE_CHANGES
    RESULT_VARIABLE HELIX_GIT_STATUS_RC
    OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT HELIX_GIT_STATUS_RC EQUAL 0)
    set(HELIX_TREE_CHANGES "git status failed (${HELIX_GIT_STATUS_RC})")
endif()
if("$ENV{HELIX_RELEASE_TAG}" STREQUAL "v${HELIX_VERSION}" AND HELIX_TREE_CHANGES STREQUAL "")
    set(HELIX_IS_RELEASE_BUILD 1)
endif()
message(STATUS "HelixScreen release build: ${HELIX_IS_RELEASE_BUILD} (tag '$ENV{HELIX_RELEASE_TAG}', "
               "version ${HELIX_VERSION}, tree changes: '${HELIX_TREE_CHANGES}')")
idf_build_set_property(HELIX_IS_RELEASE_BUILD ${HELIX_IS_RELEASE_BUILD})
project(helixscreen_esp32)
# `idf.py gen_compressed_ota` writes build/custom_ota_binaries/helixscreen_esp32.bin.xz.packed,
# the image an over-the-air update writes into the staging slot.
include(gen_compressed_ota)
# What the packaging step checks: 1 for a release build, 0 otherwise.
file(WRITE ${CMAKE_BINARY_DIR}/helix_release_build "${HELIX_IS_RELEASE_BUILD}\n")
# A build the release workflow packages carries none of the bench switches, whether or not its tag
# matches VERSION.txt. sdkconfig.local is git-ignored, so a clean tree can still hold a test key a
# release would then trust, an asset check turned off, a bench mirror, the HIL WiFi credentials
# (which the image would publish), a mock printer, a test probe or fault injection; and an overlay
# named in the environment layers on top of all of it.
if(HELIX_IS_RELEASE_BUILD OR NOT "$ENV{HELIX_RELEASE_TAG}" STREQUAL "")
    set(helix_bench_settings "")
    if(NOT CONFIG_HELIX_ASSET_CHECK)
        list(APPEND helix_bench_settings CONFIG_HELIX_ASSET_CHECK=n)
    endif()
    foreach(option CONFIG_HELIX_OTA_TEST_PUBKEY CONFIG_HELIX_HIL_WIFI_SSID CONFIG_HELIX_HIL_WIFI_PASS
                   CONFIG_HELIX_HIL_MOONRAKER_URL CONFIG_HELIX_FAULT_CRASH_HOST)
        if(NOT "${${option}}" STREQUAL "")
            list(APPEND helix_bench_settings ${option})
        endif()
    endforeach()
    foreach(option CONFIG_HELIX_NET_HIL CONFIG_HELIX_HTTP_HIL CONFIG_HELIX_MOCK_PRINTER)
        if(${option})
            list(APPEND helix_bench_settings ${option})
        endif()
    endforeach()
    if(NOT "${CONFIG_HELIX_OTA_MIRROR_URL}" STREQUAL "http://dl.helixscreen.org")
        list(APPEND helix_bench_settings CONFIG_HELIX_OTA_MIRROR_URL)
    endif()
    if(DEFINED ENV{HELIX_SDKCONFIG_OVERLAY})
        list(APPEND helix_bench_settings HELIX_SDKCONFIG_OVERLAY)
    endif()
    if(helix_bench_settings)
        message(FATAL_ERROR "A release build carries no bench settings; remove: "
                            "${helix_bench_settings} (sdkconfig.local or the environment)")
    endif()
endif()

# The ELF's SHA256 beside the image. A crash prints the first nine hex digits of the
# flashed ELF's hash ("ELF file SHA256:"), and symbolizing is only exact against that
# same ELF, so the sidecar is what a crash report is matched against.
add_custom_command(TARGET ${CMAKE_PROJECT_NAME}.elf POST_BUILD
    COMMAND sh -c "sha256sum ${CMAKE_PROJECT_NAME}.elf > ${CMAKE_PROJECT_NAME}.elf.sha256"
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    VERBATIM)

# The token database for this ELF's tokenized log records (scripts/detokenize_log.py
# reads it; the release zip ships it beside the image). With tokenizing on, an ELF
# without the strings fails the build.
set(HELIX_LOGTOK_DB_FLAGS "")
if(NOT CONFIG_HELIX_LOG_TOKENIZE)
    set(HELIX_LOGTOK_DB_FLAGS --allow-empty)
endif()
add_custom_command(TARGET ${CMAKE_PROJECT_NAME}.elf POST_BUILD
    COMMAND python3 ${HELIX_REPO_ROOT}/scripts/esp32_logtok_db.py ${HELIX_LOGTOK_DB_FLAGS}
            ${CMAKE_PROJECT_NAME}.elf ${CMAKE_PROJECT_NAME}.logtok.json
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    VERBATIM)

# LTO on the app component only: 573 KB off the image. ESP-IDF and its components
# stay out because their linker fragments place code by object name.
idf_component_get_property(helix_app_lib helixapp COMPONENT_LIB)
target_compile_options(${helix_app_lib} PRIVATE -flto)
# The assembler (on the LTO output) and the linker skip the optional padding that
# aligns branch targets to fetch boundaries: 110 KB of image (#1921). LOOP
# instructions keep their required alignment either way. ESP-IDF and LVGL code
# assembles before this link and keeps its padding.
target_link_options(${CMAKE_PROJECT_NAME}.elf PRIVATE -flto -Os
    -Wa,--no-target-align -Wl,--size-opt)
add_custom_command(TARGET ${CMAKE_PROJECT_NAME}.elf PRE_LINK
    COMMAND python3 ${CMAKE_CURRENT_LIST_DIR}/tools/lto_bss_to_psram.py
            ${CMAKE_BINARY_DIR}/esp-idf/esp_system/ld/sections.ld
    VERBATIM)
