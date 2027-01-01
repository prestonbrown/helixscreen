// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_pin_entry_modal.cpp
 * @brief PIN entry modal implementation — numeric keypad for PIN set/change/remove flows.
 */

#include "ui_pin_entry_modal.h"

#include "ui_callback_helpers.h"
#include "ui_event_safety.h"

#include <spdlog/spdlog.h>

#include <memory>
#include <utility>
#include <vector>

namespace helix::ui {

PinEntryModal* PinEntryModal::open_pad() {
    auto& stack = ModalStack::instance();
    lv_obj_t* dialog = stack.dialog_for_component("pin_entry_modal");
    return dialog ? static_cast<PinEntryModal*>(stack.owner_for(dialog)) : nullptr;
}

// Public static API

void PinEntryModal::show_pin_entry(const std::string& heading, PinCallback on_complete) {
    show_pin_entry(heading, SourcedPinCallback([cb = std::move(on_complete)](const std::string& pin,
                                                                             helix::PinSource) {
                       return cb(pin);
                   }));
}

void PinEntryModal::show_pin_entry(const std::string& heading, SourcedPinCallback on_complete) {
    spdlog::debug("[PinEntryModal] show_pin_entry: heading='{}'", heading);

    // Close any open pad first. Its callback is not called: the pad replacing it
    // usually comes from that very callback.
    if (PinEntryModal* pad = open_pad()) {
        pad->on_complete_ = nullptr;
        pad->hide();
    }

    std::unique_ptr<PinEntryModal> pad(new PinEntryModal(std::move(on_complete)));
    // The pad's subject props, then the heading as a prop the component shows.
    std::vector<const char*> attrs;
    for (const char** a = pad->pin_display_.attrs(); *a; ++a) {
        attrs.push_back(*a);
    }
    attrs.insert(attrs.end(), {"heading", heading.c_str(), nullptr});
    Modal::show_owned(std::move(pad), lv_screen_active(), attrs.data());
}

void PinEntryModal::dismiss() {
    if (PinEntryModal* pad = open_pad()) {
        pad->on_cancel();
    }
}

PinEntryModal::PinEntryModal(SourcedPinCallback on_complete)
    : on_complete_(std::move(on_complete)) {}

// Digit input handling

void PinEntryModal::on_digit(int digit, helix::PinSource source) {
    if (!dialog_) {
        return;
    }
    if (static_cast<int>(digit_buffer_.size()) >= kMaxDigits) {
        spdlog::debug("[PinEntryModal] Max digits reached, ignoring");
        return;
    }

    digit_buffer_ += static_cast<char>('0' + digit);
    remote_entry_ = remote_entry_ || source == helix::PinSource::Remote;
    spdlog::debug("[PinEntryModal] Digit entered, buffer length={}", digit_buffer_.size());
    update_dots();
    hide_error();

    // Auto-submit at max digits, deferred so on_digit() returns before on_confirm()
    // can delete this modal. A pad closed in the meantime drops the submit.
    if (static_cast<int>(digit_buffer_.size()) == kMaxDigits) {
        // on_confirm() reads remote_entry_, so the deferred submit keeps the source.
        lifetime_.defer("PinEntryModal::auto_submit", [this]() { on_confirm(); });
    }
}

void PinEntryModal::on_backspace() {
    if (!dialog_ || digit_buffer_.empty()) {
        return;
    }
    digit_buffer_.pop_back();
    spdlog::debug("[PinEntryModal] Backspace, buffer length={}", digit_buffer_.size());
    update_dots();
    hide_error();
}

void PinEntryModal::on_confirm(helix::PinSource source) {
    if (!dialog_) {
        return;
    }
    if (static_cast<int>(digit_buffer_.size()) < kMinDigits) {
        spdlog::debug("[PinEntryModal] PIN too short ({} of {} required)", digit_buffer_.size(),
                      kMinDigits);
        clear_digits();
        show_error("PIN must be at least 4 digits");
        return;
    }

    std::string pin = digit_buffer_;
    const helix::PinSource from = source == helix::PinSource::Remote || remote_entry_
                                      ? helix::PinSource::Remote
                                      : helix::PinSource::Local;
    spdlog::debug("[PinEntryModal] Confirm with {} digit PIN", pin.size());

    if (on_complete_) {
        // Callback may call show_pin_entry(), which closes this pad and opens a new one.
        auto callback = std::move(on_complete_);
        on_complete_ = nullptr;
        std::string error = callback(pin, from);
        if (!error.empty()) {
            // Callback rejected the PIN — show error and clear for retry.
            // But only if the callback did not replace this pad.
            if (is_visible()) {
                spdlog::debug("[PinEntryModal] PIN rejected: {}", error);
                on_complete_ = std::move(callback);
                clear_digits();
                show_error(error.c_str());
            }
            return;
        }
    }

    // A no-op when the callback already replaced this pad.
    hide(ModalCloseReason::ButtonPress);
}

void PinEntryModal::on_cancel() {
    spdlog::debug("[PinEntryModal] Cancel");

    // Close first, so a pad the callback opens is not replacing this one.
    auto callback = std::exchange(on_complete_, nullptr);
    hide(ModalCloseReason::ButtonPress);
    if (callback) {
        callback("", helix::PinSource::Local); // Return value ignored on cancel
    }
}

void PinEntryModal::on_dismissed() {
    if (auto callback = std::exchange(on_complete_, nullptr)) {
        callback("", helix::PinSource::Local);
    }
}

// Dot indicator updates

void PinEntryModal::update_dots() {
    pin_display_.set_digit_count(static_cast<int>(digit_buffer_.size()));
}

void PinEntryModal::clear_digits() {
    digit_buffer_.clear();
    remote_entry_ = false;
    update_dots();
    hide_error();
}

// Error label

void PinEntryModal::show_error(const char* text) {
    pin_display_.show_error(text);
}

void PinEntryModal::hide_error() {
    pin_display_.hide_error();
}

// Static XML event callbacks

void PinEntryModal::on_digit_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("pin_modal_digit_clicked");
    PinEntryModal* pad = from_event<PinEntryModal>(e);
    if (!pad) {
        return;
    }

    const int digit = key_digit(e);
    if (digit >= 0) {
        pad->on_digit(digit, pin_input_source());
    }
    LVGL_SAFE_EVENT_CB_END();
}

void PinEntryModal::on_backspace_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("pin_modal_backspace_clicked");
    if (PinEntryModal* pad = from_event<PinEntryModal>(e)) {
        pad->on_backspace();
    }
    LVGL_SAFE_EVENT_CB_END();
}

void PinEntryModal::on_confirm_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("pin_modal_confirm_clicked");
    if (PinEntryModal* pad = from_event<PinEntryModal>(e)) {
        pad->on_confirm(pin_input_source());
    }
    LVGL_SAFE_EVENT_CB_END();
}

void PinEntryModal::on_cancel_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("pin_modal_cancel_clicked");
    if (PinEntryModal* pad = from_event<PinEntryModal>(e)) {
        pad->on_cancel();
    }
    LVGL_SAFE_EVENT_CB_END();
}

// Callback registration

void PinEntryModal::register_callbacks() {
    register_xml_callbacks({
        {"pin_modal_digit_clicked", PinEntryModal::on_digit_clicked},
        {"pin_modal_backspace_clicked", PinEntryModal::on_backspace_clicked},
        {"pin_modal_confirm_clicked", PinEntryModal::on_confirm_clicked},
        {"pin_modal_cancel_clicked", PinEntryModal::on_cancel_clicked},
    });
    spdlog::debug("[PinEntryModal] Callbacks registered");
}

} // namespace helix::ui
