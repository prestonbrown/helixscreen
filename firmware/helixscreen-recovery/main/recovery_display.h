// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The recovery app's screen: a 1-bit 800x480 canvas in internal RAM, fed to the panel line by
// line from the RGB driver's bounce-buffer interrupt. Nothing the panel shows lives in PSRAM or
// flash, so the screen stays steady while flash is erased and written with the cache off.
// Text is unscii-8 (recovery_font.h) scaled up; each canvas row has one ink color.

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RECOVERY_INK_WHITE 0xffffu
#define RECOVERY_INK_GREY 0x8410u
#define RECOVERY_INK_ACCENT 0x2d7fu
#define RECOVERY_INK_ERROR 0xf9a6u

/// Recovery's backlight level: a status screen needs no more, and it keeps the board's draw low on
/// a supply that sags (#2356).
#define RECOVERY_BACKLIGHT_PERCENT 40

/// Brings up the panel, with a blank screen, dark until recovery_display_reveal() lights it at
/// RECOVERY_BACKLIGHT_PERCENT.
void recovery_display_init(void);

/// Sets the backlight, 0-100.
void recovery_display_backlight(uint8_t percent);
/// Lights the panel once the canvas drawn so far has been scanned out. Call after the first
/// screen is drawn; later calls do nothing.
void recovery_display_reveal(void);

/// Blanks rows [y, y + h).
void recovery_display_clear_rows(int y, int h);

/// Draws @p text at row @p y, @p scale times the 8x9 cell, centered across the screen, in
/// @p ink. Characters outside printable ASCII draw as '?'. Returns the height drawn.
int recovery_display_text(int y, int scale, uint16_t ink, const char* text);

/// A horizontal bar at row @p y, @p h rows high: an outline, filled to @p percent (0-100).
void recovery_display_bar(int y, int h, int percent, uint16_t ink);

#ifdef __cplusplus
}
#endif
