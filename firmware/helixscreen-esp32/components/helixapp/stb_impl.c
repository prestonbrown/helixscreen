/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * STB implementation TU. On Linux the STB_IMAGE / STB_IMAGE_RESIZE
 * implementations are hosted in src/print/thumbnail_processor.cpp, which is a
 * platform seam excluded from this component (libhv HThreadPool). The stb
 * headers are vendored portable C compiled as-is — only the implementation host
 * moved here, mirroring the Plan 2 native-audit (audit_stb_impl.c). Provides
 * stbi_load / stbi_image_free / stbi_info / stbi_failure_reason /
 * stbir_resize_uint8 used by the image-loading path (lvgl_image_writer,
 * prerendered_images, printer_image_manager).
 */
/* stbi_load() tries every decoder compiled in, so each one links. The firmware
 * reads PNG and JPEG assets and thumbnails, and printer-image import accepts
 * .bmp and .gif (printer_image_manager.cpp); the formats nothing hands it stay out. */
#define STBI_NO_PSD
#define STBI_NO_TGA
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_PNM
#define STBI_NO_LINEAR
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image.h"
#include "stb_image_resize.h"
