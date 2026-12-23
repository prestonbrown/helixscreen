# SPDX-License-Identifier: GPL-3.0-or-later
# helix_refuse_bench_settings(<what>): stop the configure, naming every bench setting the
# configuration carries, for a build the release workflow packages. sdkconfig.local is
# git-ignored, so a clean tree can still hold a test key a release would then trust, a bench
# mirror, an asset check turned off, the HIL WiFi credentials (which the image would publish), a
# mock printer, a test probe, fault injection or an abort before the confirm; and the environment
# can name an overlay that layers on top of all of it, a version that is not VERSION.txt's, or a
# recovery image built elsewhere. Both the app and the recovery app call it; an
# option a project does not define is not a setting it carries.
function(helix_refuse_bench_settings what)
    set(found "")
    if(DEFINED CONFIG_HELIX_ASSET_CHECK AND NOT CONFIG_HELIX_ASSET_CHECK)
        list(APPEND found CONFIG_HELIX_ASSET_CHECK=n)
    endif()
    foreach(option CONFIG_HELIX_OTA_TEST_PUBKEY CONFIG_HELIX_OTA_TEST_PQ_PUBKEYS
                   CONFIG_HELIX_HIL_WIFI_SSID CONFIG_HELIX_HIL_WIFI_PASS
                   CONFIG_HELIX_HIL_MOONRAKER_URL CONFIG_HELIX_FAULT_CRASH_HOST)
        if(NOT "${${option}}" STREQUAL "")
            list(APPEND found ${option})
        endif()
    endforeach()
    foreach(option CONFIG_HELIX_NET_HIL CONFIG_HELIX_HTTP_HIL CONFIG_HELIX_MOCK_PRINTER
                   CONFIG_HELIX_BENCH_ABORT_BEFORE_CONFIRM)
        if(${option})
            list(APPEND found ${option})
        endif()
    endforeach()
    if(DEFINED CONFIG_HELIX_OTA_MIRROR_URL AND
       NOT "${CONFIG_HELIX_OTA_MIRROR_URL}" STREQUAL "http://dl.helixscreen.org")
        list(APPEND found CONFIG_HELIX_OTA_MIRROR_URL)
    endif()
    if(DEFINED ENV{HELIX_SDKCONFIG_OVERLAY})
        list(APPEND found HELIX_SDKCONFIG_OVERLAY)
    endif()
    if(NOT "$ENV{HELIX_BENCH_VERSION}" STREQUAL "")
        list(APPEND found HELIX_BENCH_VERSION)
    endif()
    # A release ships the recovery app its own workflow built, never one named from outside.
    if(NOT "$ENV{HELIX_RECOVERY_BIN}" STREQUAL "")
        list(APPEND found HELIX_RECOVERY_BIN)
    endif()
    if(found)
        message(FATAL_ERROR "A release build of ${what} carries no bench settings; remove: "
                            "${found} (sdkconfig.local or the environment)")
    endif()
endfunction()
