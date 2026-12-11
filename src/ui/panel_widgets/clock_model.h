// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "display_format.h"
#include "lvgl/lvgl.h"

#include <ctime>
#include <string>

namespace helix {

/// The time, date and uptime texts every clock tile shows: `clock_time_text`,
/// `clock_date_text`, `clock_uptime_text`. One writer and one timer however many
/// clocks are placed.

/// Create and publish the three subjects. Idempotent.
void clock_model_init_subjects();

/// Write the current time, date and uptime into the subjects.
void clock_model_refresh();

/// Keep the texts ticking each second while at least one clock is on screen.
/// Every hold_ticking() is matched by one release_ticking().
void clock_model_hold_ticking();
void clock_model_release_ticking();

/// Whether the one-second tick is running.
bool clock_model_ticking();

/// The widest the time ever renders in `font`, over every hour of the day, so a box sized
/// to it never changes as the clock ticks. `format` is format_time or format_time_short.
int clock_widest_time_px(const lv_font_t* font, std::string (*format)(const struct tm*) =
                                                    helix::display_format::format_time);

} // namespace helix
