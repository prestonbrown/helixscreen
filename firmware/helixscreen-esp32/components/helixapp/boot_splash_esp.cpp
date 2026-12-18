// SPDX-License-Identifier: GPL-3.0-or-later
#include "boot_splash_esp.h"

#include "boot_splash_compose.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "thumbnail_png_stream.h"
#include "tinfl_inflate.h"

namespace {

const char* const kTag = "boot_splash";

// The dark theme's screen_bg, for a splash that does not decode.
constexpr uint16_t kFallbackBackground = 0x10A2;

} // namespace

// Embedded by this component's CMakeLists.txt (EMBED_FILES).
extern const uint8_t boot_splash_png_start[] asm("_binary_boot_splash_png_start");
extern const uint8_t boot_splash_png_end[] asm("_binary_boot_splash_png_end");

extern "C" void boot_splash_draw(uint16_t* frame, uint32_t width, uint32_t height) {
    using Inflate = helix::TinflInflate<true>;
    const int64_t start_us = esp_timer_get_time();
    // Fitted inside the frame: a splash no larger than the panel decodes at its own size.
    const helix::DecodedThumbnail decoded = helix::decode_png_thumbnail<Inflate>(
        boot_splash_png_start, static_cast<size_t>(boot_splash_png_end - boot_splash_png_start),
        static_cast<int>(width), static_cast<int>(height));
    if (!decoded.pixels) {
        ESP_LOGW(kTag, "splash did not decode (failure %d)", static_cast<int>(decoded.failure));
        boot_splash_compose(frame, width, height, kFallbackBackground, nullptr, 0, 0);
        return;
    }
    // RGB565A8: the colour plane comes first.
    const auto* colour = reinterpret_cast<const uint16_t*>(decoded.pixels);
    boot_splash_compose(frame, width, height, colour[0], colour,
                        static_cast<uint32_t>(decoded.dims.w),
                        static_cast<uint32_t>(decoded.dims.h));
    Inflate::free(decoded.pixels);
    ESP_LOGI(kTag, "%dx%d splash drawn in %lld ms, %lld ms after app start", decoded.dims.w,
             decoded.dims.h, static_cast<long long>((esp_timer_get_time() - start_us) / 1000),
             static_cast<long long>(esp_timer_get_time() / 1000));
}
