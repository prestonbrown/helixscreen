// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "esp_lcd_panel_ops.h"

// Brings up the RGB panel (reset, esp_lcd config, bounce buffers) and the
// LEDC backlight, left dark until board_display_reveal(). Aborts on failure (nothing to
// fall back to on a display device).
esp_lcd_panel_handle_t board_display_init(void);

// 0-100. LEDC 11-bit duty under the hood. A rise of more than 25 points ramps
// up over about 200ms (backlight_ramp.h); every other change is immediate. Before the
// reveal it only records the level the reveal lights at. Any task.
void board_display_backlight(uint8_t percent);

// Holds every level, the reveal's included, to at most this percent, and lowers a level
// already lit above it. After board_display_init(). Any task.
void board_display_set_ceiling(uint8_t percent);

// Lights the backlight at the last level set (100 if none), once the first frame is
// on the panel. Later calls do nothing. Any task.
void board_display_reveal(void);
