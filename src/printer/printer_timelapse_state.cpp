// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_timelapse_state.h"

#include "state/subject_macros.h"

#include <spdlog/spdlog.h>

namespace helix {

namespace {

template <typename T> bool assign(T& field, T value) {
    if (field == value) {
        return false;
    }
    field = std::move(value);
    return true;
}

void set_if_changed(lv_subject_t* subject, int value) {
    if (lv_subject_get_int(subject) != value) {
        lv_subject_set_int(subject, value);
    }
}

} // namespace

void PrinterTimelapseState::init_subjects(bool register_xml) {
    if (subjects_initialized_) {
        return;
    }
    INIT_SUBJECT_INT(timelapse_recorder, static_cast<int>(timelapse::RecorderKind::None), subjects_,
                     register_xml);
    INIT_SUBJECT_INT(timelapse_enabled, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(timelapse_capture_settings, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(timelapse_mid_print, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(timelapse_firmware_setting, -1, subjects_,
                     register_xml); // SUBJECT_OK: TimelapseChoiceKeeper observes it by pointer
    subjects_initialized_ = true;
}

void PrinterTimelapseState::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }
    subjects_.deinit_all();
    subjects_initialized_ = false;
}

void PrinterTimelapseState::clear_data() {
    const auto choice = inputs_.choice;
    inputs_ = timelapse::Inputs{};
    inputs_.choice = choice;
    if (subjects_initialized_) {
        publish();
    }
}

bool PrinterTimelapseState::set_plugin_available(bool available) {
    bool changed = assign(inputs_.plugin_available, available);
    // A plugin that went away takes its setting with it; the next printer's
    // discovery reports its own.
    if (!available) {
        changed |= assign(inputs_.plugin_enabled, false);
    }
    return changed;
}

bool PrinterTimelapseState::set_plugin_enabled(bool enabled) {
    return assign(inputs_.plugin_enabled, enabled);
}

bool PrinterTimelapseState::set_firmware_option(std::string option_id) {
    const bool changed = assign(inputs_.firmware_option_id, std::move(option_id));
    if (changed) {
        inputs_.firmware_setting.reset();
    }
    return changed;
}

bool PrinterTimelapseState::set_firmware_setting(std::optional<bool> setting) {
    return assign(inputs_.firmware_setting, setting);
}

bool PrinterTimelapseState::set_choice(std::optional<bool> choice) {
    return assign(inputs_.choice, choice);
}

void PrinterTimelapseState::publish() {
    const timelapse::Recorder& r = recorder();
    set_if_changed(&timelapse_recorder_, static_cast<int>(r.kind()));
    set_if_changed(&timelapse_enabled_, r.records_next_print(inputs_) ? 1 : 0);
    set_if_changed(&timelapse_capture_settings_, r.has_capture_settings() ? 1 : 0);
    set_if_changed(&timelapse_mid_print_, r.changes_mid_print() ? 1 : 0);
    set_if_changed(&timelapse_firmware_setting_,
                   inputs_.firmware_setting ? (*inputs_.firmware_setting ? 1 : 0) : -1);
}

} // namespace helix
