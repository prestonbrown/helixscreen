// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/subject.h"
#include "subject_managed_panel.h"
#include "timelapse_recorder.h"

#include <lvgl.h>

namespace helix {

/**
 * @brief Timelapse recording as this printer stands: the inputs the recorder
 *        reads, and the subjects every screen binds.
 *
 * Subjects:
 * - `timelapse_recorder`: timelapse::RecorderKind (0 none, 1 plugin, 2 firmware)
 * - `timelapse_enabled`: 1 when the next print records
 * - `timelapse_capture_settings`: 1 when the recorder has mode, framerate and auto-render
 * - `timelapse_mid_print`: 1 when a change during a print applies to it
 * - `timelapse_firmware_setting`: what a recording firmware last reported
 *   (-1 not reported, 0 off, 1 on)
 *
 * Main thread only; PrinterState hands it background updates.
 */
class PrinterTimelapseState {
  public:
    PrinterTimelapseState() = default;
    PrinterTimelapseState(const PrinterTimelapseState&) = delete;
    PrinterTimelapseState& operator=(const PrinterTimelapseState&) = delete;

    void init_subjects(bool register_xml = true);
    void deinit_subjects();

    /// Forgets the connected printer's inputs; the user's choice stays, since
    /// SettingsManager reports the next printer's own.
    void clear_data();

    [[nodiscard]] const timelapse::Inputs& inputs() const {
        return inputs_;
    }
    [[nodiscard]] timelapse::RecorderKind kind() const {
        return timelapse::recorder_kind(inputs_);
    }
    [[nodiscard]] const timelapse::Recorder& recorder() const {
        return timelapse::recorder(kind());
    }
    [[nodiscard]] bool records_next_print() const {
        return recorder().records_next_print(inputs_);
    }

    /// Each returns true when the input changed. The caller then publishes.
    bool set_plugin_available(bool available);
    bool set_plugin_enabled(bool enabled);
    bool set_firmware_option(std::string option_id);
    bool set_firmware_setting(std::optional<bool> setting);
    bool set_choice(std::optional<bool> choice);

    /// Writes every subject from the inputs. Writes only on change.
    void publish();

    lv_subject_t* recorder_subject() {
        return &timelapse_recorder_;
    }
    lv_subject_t* enabled_subject() {
        return &timelapse_enabled_;
    }
    lv_subject_t* capture_settings_subject() {
        return &timelapse_capture_settings_;
    }
    lv_subject_t* mid_print_subject() {
        return &timelapse_mid_print_;
    }
    lv_subject_t* firmware_setting_subject() {
        return &timelapse_firmware_setting_;
    }

  private:
    SubjectManager subjects_;
    helix::Subject timelapse_recorder_{};
    helix::Subject timelapse_enabled_{};
    helix::Subject timelapse_capture_settings_{};
    helix::Subject timelapse_mid_print_{};
    helix::Subject timelapse_firmware_setting_{};
    bool subjects_initialized_ = false;

    timelapse::Inputs inputs_;
};

} // namespace helix
