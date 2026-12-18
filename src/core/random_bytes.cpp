// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "random_bytes.h"

#include "core/file_io.h"

#include <spdlog/spdlog.h>

#include <cstdint>
#include <cstring>
#include <random>

#if defined(ESP_PLATFORM)
#include "esp_random.h"
#endif

namespace helix {

void fill_random_bytes(unsigned char* out, size_t count) {
#if defined(ESP_PLATFORM)
    // The hardware RNG; with the radio or the bootloader's entropy source on, it is
    // cryptographically strong.
    esp_fill_random(out, count);
#else
    const auto bytes = text_io::read_file("/dev/urandom", count);
    if (bytes && bytes->size() == count) {
        std::memcpy(out, bytes->data(), count);
        return;
    }
    // A short read leaves the tail uninitialized, so the whole buffer is
    // refilled rather than mixing urandom bytes with stack contents.
    spdlog::warn("[Random] /dev/urandom unavailable, using std::random_device");
    std::random_device rd;
    for (size_t i = 0; i < count; i += 4) {
        uint32_t val = rd();
        for (size_t b = 0; b < 4 && i + b < count; ++b) {
            out[i + b] = static_cast<unsigned char>((val >> (8 * b)) & 0xFF);
        }
    }
#endif
}

} // namespace helix
