# SPDX-License-Identifier: GPL-3.0-or-later
# Overrides the second-stage bootloader's main component so that it can unpack a compressed
# app image from the staging slot (ota_1) into ota_0 before booting it (bootloader_start.c).
idf_component_register(SRCS "bootloader_start.c"
                    REQUIRES bootloader bootloader_support)

idf_build_get_property(target IDF_TARGET)
set(scripts "${IDF_PATH}/components/bootloader/subproject/main/ld/${target}/bootloader.ld"
            "${IDF_PATH}/components/bootloader/subproject/main/ld/${target}/bootloader.rom.ld")
target_linker_script(${COMPONENT_LIB} INTERFACE "${scripts}")
