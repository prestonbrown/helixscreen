# SPDX-License-Identifier: GPL-3.0-or-later
#
# Compiles the repo's LVGL submodule (lib/lvgl, pinned 9.5.0 + patches) and
# lib/helix-xml UNMODIFIED, via relative paths into the main checkout.
#
# Why not the ESP-IDF managed lvgl/lvgl component: helix-xml includes
# <lvgl_private.h> (private internals) — it must be compiled against the exact
# LVGL tree it was extracted from. Version drift is guaranteed breakage, so the
# audit goes straight to the repo submodule (the plan's documented fallback).
#
# Source list mirrors Makefile:283+300 — LVGL's internal xml/expat are excluded
# because lib/helix-xml replaces them.

set(REPO_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../../..)
cmake_path(NORMAL_PATH REPO_ROOT)

file(GLOB_RECURSE LVGL_SRCS ${REPO_ROOT}/lib/lvgl/src/*.c)
file(GLOB LVGL_INTERNAL_XML
     ${REPO_ROOT}/lib/lvgl/src/xml/*.c
     ${REPO_ROOT}/lib/lvgl/src/xml/parsers/*.c
     ${REPO_ROOT}/lib/lvgl/src/libs/expat/*.c)
if(LVGL_INTERNAL_XML)
    list(REMOVE_ITEM LVGL_SRCS ${LVGL_INTERNAL_XML})
endif()

file(GLOB HELIX_XML_SRCS
     ${REPO_ROOT}/lib/helix-xml/src/xml/*.c
     ${REPO_ROOT}/lib/helix-xml/src/xml/parsers/*.c
     ${REPO_ROOT}/lib/helix-xml/src/libs/expat/*.c)

# Medium-tier (800x480 K-Touch) compiled font faces. These are FIRMWARE-LOCAL
# RLE-COMPRESSED twins of the assets/fonts/ faces (bitmap_format=1), regenerated
# from the SAME TTFs / codepoint ranges / bpp by scripts/esp32_regen_compressed_
# fonts.sh with lv_font_conv compression enabled — identical symbol names, glyph
# sets, and sizes, ~44% smaller in flash. Decompressed at render time via
# LV_USE_FONT_COMPRESSED=1 (lv_conf.h). We do NOT reuse assets/fonts/*.c: those
# stay plain (bitmap_format=0) because they're shared with desktop and weak ARM
# devices where per-glyph decompression cost is untested. Kept in lockstep with
# LV_FONT_CUSTOM_DECLARE in lv_conf.h (all faces non-const shims). CJK
# companions are Plan 5.
#
# All 11 faces (noto_sans_18, noto_sans_bold_28, noto_sans_light_16,
# noto_sans_light_12, mdi_icons_48, mdi_icons_64, noto_sans_26,
# source_code_pro_14, mdi_icons_16, mdi_icons_24, mdi_icons_32) load at boot
# from runtime .bin files in the frogfs storage partition (Stage B fonts->frogfs
# enabler); none compiles glyph data into the app image.
# moved_fonts_shim.c (component root, NOT under fonts/) provides their zero-init
# writable lv_font_t symbols so every &symbol call site keeps linking; the boot
# loader struct-copies the .bin-loaded font into each shim and falls back to
# LVGL's built-in lv_font_montserrat_14 (LV_FONT_DEFAULT) on load failure.
set(HELIX_FONT_SRCS
    ${CMAKE_CURRENT_LIST_DIR}/moved_fonts_shim.c)

# ESP32-S3 PIE SIMD blend/fill assembly (vendored esp_lvgl_port, Apache-2.0 —
# see simd/esp_lvgl_port_lv_blend.h for provenance). The *_esp32s3.S files
# define the generic lv_*_esp symbols that esp_lvgl_port_lv_blend.c's wrappers
# call for LVGL's blend translation units; lv_macro_*.S are include-only macro
# libraries the others pull in.
file(GLOB HELIX_SIMD_SRCS ${CMAKE_CURRENT_LIST_DIR}/simd/*_esp32s3.S)
list(APPEND HELIX_SIMD_SRCS ${CMAKE_CURRENT_LIST_DIR}/simd/esp_lvgl_port_lv_blend.c)

idf_component_register(
    SRCS ${LVGL_SRCS} ${HELIX_XML_SRCS} ${HELIX_FONT_SRCS} ${HELIX_SIMD_SRCS}
         anomaly_stub.c helix_lvgl_abi_check.c lodepng_rom.c
    INCLUDE_DIRS
        ${CMAKE_CURRENT_LIST_DIR}      # adapted lv_conf.h (RGB565)
        ${CMAKE_CURRENT_LIST_DIR}/simd # esp_lvgl_port_lv_blend.h (ASM_CUSTOM)
        ${REPO_ROOT}/lib/lvgl          # lvgl.h, lvgl_private.h
        ${REPO_ROOT}/lib/lvgl/src      # helix-xml submodule includes <misc/lv_types.h>, <lv_conf_internal.h> (desktop parity: LVGL_INC has both)
        ${REPO_ROOT}/lib/helix-xml     # helix_xml.h
    PRIV_REQUIRES pthread esp_timer)

# UI hot paths at -O2. The image ships -Os globally (a global -O2 measured
# +1.4MB over BOTH ota slots — a hard overflow). The software renderer's
# blend/fill/glyph loops (lib/lvgl/src/draw/**), LVGL's object, style, event
# and layout core, and the XML engine with expat are where panel builds and
# repaints spend their time; together they cost ~35KB at -O2 and make K-Touch
# full-screen renders 10-18% and panel builds 4-6% faster. GCC honors the last
# -O flag, so appending -O2 per-source overrides the global -Os for exactly
# these files.
file(GLOB_RECURSE LVGL_DRAW_SRCS ${REPO_ROOT}/lib/lvgl/src/draw/*.c)
file(GLOB_RECURSE LVGL_CORE_SRCS ${REPO_ROOT}/lib/lvgl/src/core/*.c ${REPO_ROOT}/lib/lvgl/src/misc/*.c
     ${REPO_ROOT}/lib/lvgl/src/layouts/*.c)
set(LVGL_MOVED_CORE_SRCS ${REPO_ROOT}/lib/lvgl/src/image/lv_image_decoder.c
    ${REPO_ROOT}/lib/lvgl/src/fs/lv_fs.c ${REPO_ROOT}/lib/lvgl/src/logging/lv_log.c)
set_source_files_properties(${LVGL_DRAW_SRCS} ${LVGL_CORE_SRCS} ${LVGL_MOVED_CORE_SRCS} ${HELIX_XML_SRCS}
    PROPERTIES COMPILE_OPTIONS "-O2")

# lodepng without its 8 KB CRC tables and its ~6 KB of error strings:
# lodepng_rom.c computes the CRC in ROM and returns one fixed error text. Only
# lodepng.c drops its error_text definition; lv_lodepng.c still sees the
# declaration and logs the numeric code beside it.
set_source_files_properties(${REPO_ROOT}/lib/lvgl/src/libs/lodepng/lodepng.c
    PROPERTIES COMPILE_DEFINITIONS "LODEPNG_NO_COMPILE_ERROR_TEXT")

# LV_KCONFIG_IGNORE: helix-xml ships lv_conf_internal.h without the sibling
# lv_conf_kconfig.h; we configure via lv_conf.h, not ESP-IDF Kconfig.
# LV_LVGL_H_INCLUDE_SIMPLE: the font .c sources under assets/fonts/ guard
# their include with this macro (desktop resolves the #else branch,
# "lvgl/lvgl.h", via its own -isystem lib path instead) — firmware only
# exposes lib/lvgl as an include dir, so take the #include "lvgl.h" branch.
# LV_CONF_PATH pins the ONE lv_conf.h every ESP component compiles against.
# Without it, helixapp's include path (which carries ${REPO_ROOT}) resolves the
# repo-root DESKTOP lv_conf.h (LV_COLOR_DEPTH=32) while helixcore/LVGL resolves
# this firmware one (16) — two configs in one image, divergent lv_color_t and
# lv_style_t layouts, memory corruption across the boundary. LV_CONF_PATH takes
# precedence over LV_CONF_INCLUDE_SIMPLE in lv_conf_internal.h, so the repo-root
# copy becomes unreachable in firmware builds regardless of -I ordering.
target_compile_definitions(${COMPONENT_LIB} PUBLIC
    "LV_CONF_PATH=\"${CMAKE_CURRENT_LIST_DIR}/lv_conf.h\""
    LV_CONF_INCLUDE_SIMPLE LV_KCONFIG_IGNORE
    LV_LVGL_H_INCLUDE_SIMPLE)
target_compile_definitions(${COMPONENT_LIB} PRIVATE LODEPNG_NO_COMPILE_CRC)
# LVGL 9.5 sources trip -Wformat and old-style warnings on Xtensa GCC; the
# audit measures compile/link viability, not warning hygiene.
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-format -Wno-unused-variable)
