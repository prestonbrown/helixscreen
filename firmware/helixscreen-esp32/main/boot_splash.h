// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdint.h>

// Draws the boot splash (main/boot_splash.png, made by scripts/esp32_splash_image.py)
// into an RGB565 frame: the logo centred on the colour of the image's corner pixel.
// The PNG decodes into PSRAM through the stb_image the app already links. A splash
// that fails to decode leaves a plain background, logged.
void boot_splash_draw(uint16_t* frame, uint32_t width, uint32_t height);
