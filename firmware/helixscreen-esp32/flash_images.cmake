# SPDX-License-Identifier: GPL-3.0-or-later
#
# Where `idf.py flash`, `idf.py app-flash` and the release's flash_args write each image. Included
# by CMakeLists.txt after project(), once every component has registered its images.
#
# ESP-IDF writes the app at the partition the bootloader starts by default, which is `factory`
# whenever the table has one. Here `factory` holds the recovery app (firmware/helixscreen-recovery)
# and the app belongs in ota_0, so the app's entries are moved to ota_0 and the recovery image
# takes `factory`. A board is never flashed without the app that installs its updates.

partition_table_get_partition_info(helix_factory_offset
    "--partition-type app --partition-subtype factory" "offset")
partition_table_get_partition_info(helix_ota0_offset
    "--partition-type app --partition-subtype ota_0" "offset")
if(NOT helix_factory_offset OR NOT helix_ota0_offset)
    message(FATAL_ERROR "partitions.csv needs a factory partition (recovery app) and ota_0 (app)")
endif()

# Drops every entry for ${file} from a flash target's image lists.
function(helix_drop_flash_image target file)
    foreach(prop IMAGES FLASH_FILE FLASH_ENTRY)
        get_property(entries TARGET ${target} PROPERTY ${prop})
        list(FILTER entries EXCLUDE REGEX "${file}")
        set_property(TARGET ${target} PROPERTY ${prop} "${entries}")
    endforeach()
endfunction()

idf_build_get_property(helix_build_dir BUILD_DIR)
set(helix_app_image "${helix_build_dir}/${PROJECT_BIN}")
foreach(target flash app-flash)
    helix_drop_flash_image(${target} "${PROJECT_BIN}")
    esptool_py_flash_target_image(${target} app "${helix_ota0_offset}" "${helix_app_image}")
endforeach()

# HELIX_RECOVERY_BIN names the recovery image (default: that project's build directory). It is
# copied into this build directory because flash_args lists its images relative to it.
if(DEFINED ENV{HELIX_RECOVERY_BIN})
    set(helix_recovery_source "$ENV{HELIX_RECOVERY_BIN}")
else()
    set(helix_recovery_source
        "${CMAKE_CURRENT_LIST_DIR}/../helixscreen-recovery/build/helixscreen_recovery.bin")
endif()
if(EXISTS "${helix_recovery_source}")
    # configure_file reconfigures when the recovery image changes.
    set(helix_recovery_image "${helix_build_dir}/recovery/helixscreen_recovery.bin")
    configure_file("${helix_recovery_source}" "${helix_recovery_image}" COPYONLY)
    esptool_py_flash_target_image(flash recovery "${helix_factory_offset}" "${helix_recovery_image}")
elseif(NOT "$ENV{HELIX_RELEASE_TAG}" STREQUAL "")
    message(FATAL_ERROR "No recovery app image at ${helix_recovery_source}: build "
                        "firmware/helixscreen-recovery first (a release ships both)")
else()
    message(WARNING "No recovery app image at ${helix_recovery_source}: `idf.py flash` writes "
                    "this app without one, and the board cannot install updates over the air")
endif()
