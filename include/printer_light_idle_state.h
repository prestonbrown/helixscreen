// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/subject.h"
#include "json_fwd.h"
#include "led/idle_timer_picker.h"
#include "subject_managed_panel.h"

#include <lvgl.h>
#include <string>

namespace helix {

/// The firmware's idle light timer (light_hold::idle_timer()): what its status object
/// reports, kept as the picker shows it. One of PrinterState's domain sub-states.
/// Main thread only.
class PrinterLightIdleState {
  public:
    PrinterLightIdleState() = default;
    PrinterLightIdleState(const PrinterLightIdleState&) = delete;
    PrinterLightIdleState& operator=(const PrinterLightIdleState&) = delete;

    void init_subjects(bool register_xml = true);
    void deinit_subjects();

    /// The Klipper object that reports the timer; empty when the printer has none.
    void set_status_object(std::string name);

    /// Forget the printer: the object and what it reported.
    void clear_data();

    /// Applies the timer's object of a Klipper status frame; a frame without one changes
    /// nothing.
    void update_from_status(const nlohmann::json& status);

    /// The light hold suspended or gave back the firmware's timer.
    void set_timer_suspended(bool suspended);

    /// The user picked @p seconds (0 = Never).
    void note_pick(int seconds);

    [[nodiscard]] const light_hold::IdleTimerReading& reading() const {
        return reading_;
    }

    /// Counts every change of what the picker shows.
    lv_subject_t* get_version_subject() {
        return &light_idle_version_;
    }

  private:
    void bump();

    SubjectManager subjects_;
    helix::Subject light_idle_version_{};
    light_hold::IdleTimerReading reading_;
    std::string status_object_;
    bool subjects_initialized_ = false;
};

} // namespace helix
