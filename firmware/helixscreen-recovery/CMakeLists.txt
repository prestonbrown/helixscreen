# SPDX-License-Identifier: GPL-3.0-or-later
#
# The K-Touch recovery app (main/recovery_main.cpp), flashed into the `factory` partition of
# firmware/helixscreen-esp32/partitions.csv. A separate IDF project: build it before the
# HelixScreen app, whose `idf.py flash` and release flash_args include this image.
cmake_minimum_required(VERSION 3.16)

set(SDKCONFIG_DEFAULTS "sdkconfig.defaults")
# A git-ignored sdkconfig.local carries bench settings (a test key, a local mirror).
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.local")
    list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.local")
endif()

# The handoff, the trusted keys and mirror (Kconfig) and the plain-TCP transport are the
# HelixScreen app's own components.
set(HELIX_APP_DIR "${CMAKE_CURRENT_LIST_DIR}/../helixscreen-esp32")
set(EXTRA_COMPONENT_DIRS
    "${HELIX_APP_DIR}/components/recovery_handoff"
    "${HELIX_APP_DIR}/components/plain_tcp_transport")
# Only what the recovery app uses is built.
set(COMPONENTS main)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(COMPILE_DEFINITIONS "FMT_USE_LOCALE=0" APPEND)
get_filename_component(HELIX_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
idf_build_set_property(COMPILE_OPTIONS "-fmacro-prefix-map=${HELIX_REPO_ROOT}/=" APPEND)

# The image reports VERSION.txt, as the app built from the same commit does.
set(HELIX_VERSION_FILE "${CMAKE_CURRENT_LIST_DIR}/../../VERSION.txt")
file(STRINGS "${HELIX_VERSION_FILE}" HELIX_VERSION LIMIT_COUNT 1)
string(STRIP "${HELIX_VERSION}" HELIX_VERSION)
set(PROJECT_VER "${HELIX_VERSION}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${HELIX_VERSION_FILE}")

project(helixscreen_recovery)

# A build the release workflow packages trusts only the release keys and the release mirror.
if(NOT "$ENV{HELIX_RELEASE_TAG}" STREQUAL "")
    if(NOT "${CONFIG_HELIX_OTA_TEST_PUBKEY}" STREQUAL "" OR
       NOT "${CONFIG_HELIX_OTA_MIRROR_URL}" STREQUAL "http://dl.helixscreen.org")
        message(FATAL_ERROR "A release build of the recovery app carries no bench settings; "
                            "remove CONFIG_HELIX_OTA_TEST_PUBKEY / CONFIG_HELIX_OTA_MIRROR_URL "
                            "from sdkconfig.local")
    endif()
endif()
