// SPDX-License-Identifier: GPL-3.0-or-later
#include "boot_splash.h"

#include "boot_splash_compose.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "stb_image.h"

static const char* TAG = "boot_splash";

// Embedded by main/CMakeLists.txt (EMBED_FILES).
extern const uint8_t boot_splash_png_start[] asm("_binary_boot_splash_png_start");
extern const uint8_t boot_splash_png_end[] asm("_binary_boot_splash_png_end");

// The dark theme's screen_bg, for a splash that does not decode.
#define BOOT_SPLASH_FALLBACK_BG 0x10A2

void boot_splash_draw(uint16_t* frame, uint32_t width, uint32_t height) {
    const int64_t start_us = esp_timer_get_time();
    int img_w = 0, img_h = 0, channels = 0;
    uint8_t* rgb = stbi_load_from_memory(boot_splash_png_start,
                                         (int)(boot_splash_png_end - boot_splash_png_start), &img_w,
                                         &img_h, &channels, 3);
    if (!rgb) {
        ESP_LOGW(TAG, "splash did not decode: %s", stbi_failure_reason());
        boot_splash_compose(frame, width, height, BOOT_SPLASH_FALLBACK_BG, NULL, 0, 0);
        return;
    }
    boot_splash_compose(frame, width, height, boot_splash_rgb565(rgb), rgb, (uint32_t)img_w,
                        (uint32_t)img_h);
    stbi_image_free(rgb);
    ESP_LOGI(TAG, "%dx%d splash drawn in %lld ms, %lld ms after app start", img_w, img_h,
             (long long)((esp_timer_get_time() - start_us) / 1000),
             (long long)(esp_timer_get_time() / 1000));
}
