// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_pin_utils.h"

#include "core/subject.h"
#include "format_utils.h"
#include "remote_screen_settings_manager.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cstring>

namespace helix::ui {

namespace {
// The error line is blank rather than empty, so it keeps its height.
constexpr const char* kBlankError = " ";
} // namespace

int key_digit(lv_event_t* e) {
    const auto* key = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    const char* name = key ? lv_obj_get_name(key) : nullptr;
    const size_t len = name ? strlen(name) : 0;
    if (len == 0 || name[len - 1] < '0' || name[len - 1] > '9') {
        spdlog::warn("[Keypad] Cannot read a digit from key '{}'", name ? name : "");
        return -1;
    }
    return name[len - 1] - '0';
}

helix::PinSource pin_input_source() {
    return helix::RemoteScreenSettingsManager::instance().input_is_remote()
               ? helix::PinSource::Remote
               : helix::PinSource::Local;
}

std::string pin_wait_message(int seconds) {
    // A PIN wait never reaches an hour, so the clock reads m:ss.
    return fmt::format(fmt::runtime(lv_tr("Too many wrong PINs.\nTry again in {}")),
                       helix::format::clock(seconds));
}

std::string pin_attempt_message(const helix::PinAttempt& attempt) {
    if (attempt.wait_seconds > 0) {
        return pin_wait_message(attempt.wait_seconds);
    }
    return lv_tr("Wrong PIN");
}

PinDisplay::PinDisplay(const char* prefix, Keys keys) : names_(prefix) {
    digits_.init_int(0);
    names_.publish(&digits_, "digits_subject", "digits");
    error_.init_string(error_buf_, nullptr, sizeof(error_buf_), kBlankError);
    names_.publish(&error_, "error_subject", "error");
    if (keys == Keys::CanWait) {
        waiting_.init_int(0);
        names_.publish(&waiting_, "waiting_subject", "waiting");
    }
}

void PinDisplay::set_waiting(bool waiting) {
    if (waiting_.is_live()) {
        lv_subject_set_int(&waiting_, waiting ? 1 : 0);
    }
}

void PinDisplay::set_digit_count(int count) {
    lv_subject_set_int(&digits_, count);
}

void PinDisplay::show_error(const char* text) {
    lv_subject_set_string(&error_, text);
}

void PinDisplay::hide_error() {
    lv_subject_set_string(&error_, kBlankError);
}

} // namespace helix::ui
