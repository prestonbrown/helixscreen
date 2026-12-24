# SPDX-License-Identifier: GPL-3.0-or-later
#
# The iOS app: cmake/helix_app.cmake builds everything the Android app builds,
# and this file adds what only iOS has. Configure for the simulator with
#   cmake -S ios -B build/ios-sim -G Ninja -DCMAKE_SYSTEM_NAME=iOS \
#         -DCMAKE_OSX_SYSROOT=iphonesimulator -DCMAKE_OSX_ARCHITECTURES=arm64 \
#         -DCMAKE_BUILD_TYPE=Debug
# (docs/devel/IOS.md).

cmake_minimum_required(VERSION 3.21)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
    message(FATAL_ERROR "ios/ configures only with -DCMAKE_SYSTEM_NAME=iOS")
endif()
if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "16.0" CACHE STRING "Oldest iOS the app runs on" FORCE)
endif()

# CMake leaves the processor empty for iOS, and libraries that pick their SIMD sources
# by it (libyuv) would then compile none while their headers still call them.
if(NOT CMAKE_SYSTEM_PROCESSOR)
    if(NOT CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
        message(FATAL_ERROR "build one architecture, -DCMAKE_OSX_ARCHITECTURES=arm64")
    endif()
    set(CMAKE_SYSTEM_PROCESSOR arm64)
endif()

project(HelixScreen C CXX OBJC OBJCXX)

get_filename_component(PROJECT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

# An iOS app loads no bundled dylib, so SDL links statically, and SDL2main's main()
# starts UIKit and calls the app's SDL_main from the app delegate.
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)
# SDL's HIDAPI game controller driver links CoreBluetooth, and App Store Connect then asks
# for a Bluetooth permission text. The app reads no game controller.
set(SDL_HIDAPI OFF CACHE BOOL "" FORCE)
set(HELIX_SDL2_TARGET SDL2-static)
set(HELIX_APP_KIND bundle)
# Discovery browses through Network.framework (ios_mdns_discovery.mm): raw multicast
# sockets need an entitlement Apple grants by hand.
set(HELIX_APP_REPLACED_SOURCES src/network/mdns_discovery.cpp)
include("${PROJECT_ROOT}/cmake/helix_app.cmake")

target_compile_definitions(main PRIVATE
    HELIX_PLATFORM_IOS
    # Crash reports name the build they came from, as each cross target does.
    HELIX_BINARY_VARIANT="ios"
    # The timelapse player decodes with an ffmpeg child process or the platform's codec,
    # and an iOS app can spawn no process and has no platform frame source, so the viewer
    # is compiled out. Capture control (settings, render) stays.
    HELIX_HAS_TIMELAPSE_VIEWER=0
    # App Store guideline 2.5.2 bars an app from downloading and running code that changes
    # its features, which is what a Lua plugin is.
    HELIX_HAS_PLUGINS=0
)

# LVGL's SDL driver sizes the window to the device screen for an app build
# (patches/lvgl_sdl_window.patch).
target_compile_definitions(lvgl PRIVATE HELIX_PLATFORM_IOS)
target_sources(main PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/ios_safe_area.m")
target_sources(main PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/ios_orientation.mm")
# HTTPS for the update check, telemetry and https camera snapshots: libhv has no SSL here.
target_sources(main PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/ios_https.mm")
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/ios_https.mm"
    PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
target_sources(main PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/ios_mdns_discovery.mm")
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/ios_mdns_discovery.mm"
    PROPERTIES COMPILE_OPTIONS "-fobjc-arc")

find_library(z-lib z)
target_link_libraries(main
    SDL2main
    ${z-lib}
    "-framework Foundation"
    "-framework Network"
)

# CFBundleVersion is the build number the App Store orders uploads by. It is the same
# one-way number the Android versionCode is, packed from VERSION.txt by the one script
# that defines it, so a prerelease sorts below the release it leads to.
execute_process(
    COMMAND "${PROJECT_ROOT}/scripts/android-version-code.sh"
    OUTPUT_VARIABLE HELIX_IOS_BUILD_NUMBER
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0 OR NOT HELIX_IOS_BUILD_NUMBER MATCHES "^[0-9]+$")
    message(FATAL_ERROR "scripts/android-version-code.sh gave no build number for VERSION.txt")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_ROOT}/VERSION.txt")

set(HELIX_IOS_BUNDLE_ID "org.helixscreen.app" CACHE STRING "CFBundleIdentifier")
set_target_properties(main PROPERTIES
    OUTPUT_NAME HelixScreen
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.in"
    MACOSX_BUNDLE_GUI_IDENTIFIER "${HELIX_IOS_BUNDLE_ID}"
    MACOSX_BUNDLE_BUNDLE_NAME "HelixScreen"
    MACOSX_BUNDLE_BUNDLE_VERSION "${HELIX_IOS_BUILD_NUMBER}"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${HELIX_VERSION_MAJOR}.${HELIX_VERSION_MINOR}.${HELIX_VERSION_PATCH}"
)

# Resources: ui_xml/ and assets/ are read in place from the bundle
# (include/system/ios_storage.h). Assets the release packages leave out stay out:
# the list is mk/cross.mk's RELEASE_ASSETS_EXCLUDE, read rather than copied. The
# compiled font sources are linked into the binary and never read from disk.
file(STRINGS "${PROJECT_ROOT}/mk/cross.mk" _release_excl REGEX "^RELEASE_ASSETS_EXCLUDE := ")
if(NOT _release_excl)
    message(FATAL_ERROR "mk/cross.mk has no RELEASE_ASSETS_EXCLUDE line to read")
endif()
string(REGEX REPLACE "^RELEASE_ASSETS_EXCLUDE := " "" _release_excl "${_release_excl}")
separate_arguments(_release_excl)
set(_rsync_excludes --exclude=fonts/*.c)
foreach(_path IN LISTS _release_excl)
    string(REGEX REPLACE "^assets/" "" _path "${_path}")
    list(APPEND _rsync_excludes "--exclude=/${_path}")
endforeach()

# Translation files no locale loads: scripts/translation_packs.py is the list every
# packager shares.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
execute_process(
    COMMAND "${Python3_EXECUTABLE}" -c
        "import sys; sys.path.insert(0, sys.argv[1]); from translation_packs import UNLOADED_TRANSLATION_FILES as u; print(';'.join(u), end='')"
        "${PROJECT_ROOT}/scripts"
    OUTPUT_VARIABLE _unloaded_translations
    RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0 OR NOT _unloaded_translations)
    message(FATAL_ERROR "scripts/translation_packs.py gave no unloaded translation list")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${PROJECT_ROOT}/scripts/translation_packs.py" "${PROJECT_ROOT}/mk/cross.mk")
set(_ui_xml_excludes)
foreach(_name IN LISTS _unloaded_translations)
    list(APPEND _ui_xml_excludes "--exclude=/translations/${_name}")
endforeach()

set(_bundle_dir "$<TARGET_BUNDLE_CONTENT_DIR:main>")
add_custom_command(TARGET main POST_BUILD
    COMMAND rsync -a --delete --delete-excluded ${_ui_xml_excludes} "${PROJECT_ROOT}/ui_xml/" "${_bundle_dir}/ui_xml/"
    COMMAND rsync -a --delete --delete-excluded ${_rsync_excludes} "${PROJECT_ROOT}/assets/" "${_bundle_dir}/assets/"
    COMMENT "Copying ui_xml/ and assets/ into the app bundle"
    VERBATIM
)

add_custom_command(TARGET main POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_bundle_dir}/licenses"
    COMMAND ${CMAKE_COMMAND} -E copy "${PROJECT_ROOT}/LICENSE" "${PROJECT_ROOT}/LICENSE-EXCEPTIONS.md"
        "${PROJECT_ROOT}/COPYRIGHT" "${_bundle_dir}/licenses"
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_ROOT}/scripts/third_party_notices.py" write
        "${_bundle_dir}/licenses/THIRD-PARTY-NOTICES.txt"
    COMMENT "Copying the license files into the app bundle"
    VERBATIM
)

# The app icon: actool compiles the asset catalog into Assets.car plus the AppIcon PNGs
# that Info.plist.in's CFBundleIcons names. App Store Connect rejects an upload without them.
if(CMAKE_OSX_SYSROOT MATCHES "[Ss]imulator")
    set(_actool_platform iphonesimulator)
else()
    set(_actool_platform iphoneos)
endif()
add_custom_command(TARGET main POST_BUILD
    COMMAND xcrun actool "${CMAKE_CURRENT_SOURCE_DIR}/Assets.xcassets"
        --compile "${_bundle_dir}"
        --platform ${_actool_platform}
        --minimum-deployment-target ${CMAKE_OSX_DEPLOYMENT_TARGET}
        --target-device iphone --target-device ipad
        --app-icon AppIcon
        --output-partial-info-plist "${CMAKE_CURRENT_BINARY_DIR}/actool-partial-Info.plist"
        --output-format human-readable-text --notices --warnings --errors
    COMMENT "Compiling the app icon"
    VERBATIM
)
