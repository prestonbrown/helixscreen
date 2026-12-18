// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_light_idle_state.h"

#include "json_utils.h"
#include "state/subject_macros.h"

#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix {

void PrinterLightIdleState::init_subjects(bool register_xml) {
    if (subjects_initialized_) {
        return;
    }
    INIT_SUBJECT_INT(light_idle_version, 0, subjects_, register_xml);
    subjects_initialized_ = true;
}

void PrinterLightIdleState::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }
    subjects_.deinit_all();
    subjects_initialized_ = false;
}

void PrinterLightIdleState::set_status_object(std::string name) {
    if (name == status_object_) {
        return;
    }
    status_object_ = std::move(name);
    reading_.clear();
    bump();
}

void PrinterLightIdleState::clear_data() {
    status_object_.clear();
    reading_.clear();
    bump();
}

void PrinterLightIdleState::update_from_status(const nlohmann::json& status) {
    if (status_object_.empty()) {
        return;
    }
    const auto* object = json_util::find_member(status, status_object_);
    if (object == nullptr) {
        return;
    }
    reading_.on_status(json_util::read_field<bool>(*object, "enabled"),
                       json_util::read_field<double>(*object, "timeout"));
    spdlog::debug("[LightIdle] {}: enabled={} timeout={}s suspended={}", status_object_,
                  reading_.firmware_enabled(), reading_.timeout_sec(), reading_.suspended());
    bump();
}

void PrinterLightIdleState::set_timer_suspended(bool suspended) {
    reading_.set_suspended(suspended);
    bump();
}

void PrinterLightIdleState::note_pick(int seconds) {
    // Only a suspended timer needs it: otherwise the firmware's next frame is the answer.
    if (reading_.suspended()) {
        reading_.note_pick_while_suspended(seconds);
        bump();
    }
}

void PrinterLightIdleState::bump() {
    if (subjects_initialized_) {
        lv_subject_set_int(&light_idle_version_, lv_subject_get_int(&light_idle_version_) + 1);
    }
}

} // namespace helix
