// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Draws the boot splash (boot_splash.png beside this file, made by
// scripts/esp32_splash_image.py) into an RGB565 frame: the logo centered on the
// color of the image's corner pixel. The PNG decodes into PSRAM through the app's
// thumbnail decoder and the ROM's inflater. A splash that fails to decode leaves a
// plain background, logged.
void boot_splash_draw(uint16_t* frame, uint32_t width, uint32_t height);

#ifdef __cplusplus
}
#endif
