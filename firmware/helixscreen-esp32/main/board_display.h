// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "esp_lcd_panel_ops.h"

#include <stdbool.h>
#include <stdint.h>

// Brings up the RGB panel (reset, esp_lcd config, bounce buffers) and the
// LEDC backlight, ramping it up to full brightness. Aborts on failure (nothing to fall
// back to on a display device).
esp_lcd_panel_handle_t board_display_init(void);

// 0-100. LEDC 11-bit duty under the hood. A rise of more than 25 points ramps
// up over about 200ms (backlight_ramp.h); every other change is immediate. UI thread.
void board_display_backlight(uint8_t percent);

// False when the LEDC channel failed to come up: the backlight stays at its
// power-on level and board_display_backlight() does nothing.
bool board_display_backlight_available(void);
