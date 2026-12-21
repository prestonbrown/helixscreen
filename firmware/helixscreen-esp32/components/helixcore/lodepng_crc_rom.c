// SPDX-License-Identifier: GPL-3.0-or-later
// lodepng's PNG chunk CRC (CRC-32, as zlib computes it) from the ESP32-S3 ROM,
// which holds the table in mask ROM rather than in the app image.
#include "esp_rom_crc.h"

#include <stddef.h>

unsigned lodepng_crc32(const unsigned char* data, size_t length) {
    return esp_rom_crc32_le(0, data, (uint32_t)length);
}
