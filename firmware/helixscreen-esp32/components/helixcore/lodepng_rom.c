// SPDX-License-Identifier: GPL-3.0-or-later
// lodepng's CRC and error text, sized for the app image (CMakeLists.txt builds
// lodepng with LODEPNG_NO_COMPILE_CRC and LODEPNG_NO_COMPILE_ERROR_TEXT).
#include "esp_rom_crc.h"
#include "libs/lodepng/lodepng.h"

// The ROM's CRC-32 is the PNG one (reflected 0xEDB88320, init and final
// inversion inside the call), so a seed of 0 gives lodepng's result without
// its 8 KB of slicing tables.
unsigned lodepng_crc32(const unsigned char* data, size_t length) {
    return esp_rom_crc32_le(0, data, length);
}

// LVGL logs this next to the numeric code; lodepng.c's switch() lists what
// each code means.
const char* lodepng_error_text(unsigned code) {
    (void)code;
    return "lodepng error (code meanings: lib/lvgl/src/libs/lodepng/lodepng.c)";
}
