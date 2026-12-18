// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file print_progress_text.h
 * @brief The print-status panel's progress text.
 *
 * Owns the string subjects the progress card binds to (layer, filament used,
 * elapsed, remaining, ETA, speed, flow) and the formatting behind them. The
 * panel decides when a value is worth showing; this decides how it reads.
 *
 * @threading Main thread only.
 */

#pragma once

#include "core/subject.h"
#include "format_utils.h"
#include "lvgl.h"
#include "print_lifecycle_state.h"
#include "subject_managed_panel.h"

#include <ctime>
#include <string>

namespace helix {
class PrinterState;
} // namespace helix

namespace helix::ui {

/// "Done 10:21 PM", plus " +N" when the finish falls N calendar days after
/// today; empty while there is no estimate.
[[nodiscard]] std::string finish_text(const helix::format::FinishClock& clock);

class PrintProgressText {
  public:
    PrintProgressText(PrinterState& printer_state, const PrintLifecycleState& lifecycle)
        : printer_state_(printer_state), lifecycle_(lifecycle) {}

    PrintProgressText(const PrintProgressText&) = delete;
    PrintProgressText& operator=(const PrintProgressText&) = delete;

    /// Initialise and register every subject. @p subjects frees them.
    void init_subjects(SubjectManager& subjects);

    /// "Layer n / m" from the lifecycle's layer counters.
    void refresh_layer();
    /// Blank the layer text (preparing has no layers yet).
    void clear_layer();
    /// Filament used so far, empty when none.
    void refresh_filament_used();
    /// The live toolhead speed and volumetric flow.
    void refresh_speed_flow();

    /// The live rates as last refreshed, speed over flow: "187 mm/s\n12.0 mm³/s".
    [[nodiscard]] const char* speed_text() const {
        return speed_buf_;
    }

    void show_elapsed(int seconds);
    void show_remaining(int seconds);
    /// Remaining time plus the wall-clock time it ends at.
    void show_time_left(int seconds);
    /// "Done 10:21" from the last remaining time, read against @p now (0: the
    /// current time). Every remaining and elapsed update calls it.
    void refresh_finish(std::time_t now = 0);

  private:
    PrinterState& printer_state_;
    const PrintLifecycleState& lifecycle_;

    helix::Subject layer_text_subject_{};
    helix::Subject filament_used_text_subject_{};
    helix::Subject elapsed_subject_{};
    helix::Subject remaining_subject_{};
    helix::Subject eta_subject_{};
    helix::Subject finish_subject_{};

    char layer_text_buf_[80] = "Layer 0 / 0";
    char filament_used_text_buf_[32] = "";
    char elapsed_buf_[32] = "0h 00m";
    char remaining_buf_[32] = "0h 00m";
    char eta_buf_[32] = "";
    int remaining_seconds_ = 0;
    char finish_buf_[48] = ""; // "Done 10:21 PM +1"
    char speed_buf_[48] = "0 mm/s\n0.0 mm\xC2\xB3/s";
};

} // namespace helix::ui
