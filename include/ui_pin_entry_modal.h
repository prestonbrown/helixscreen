// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_pin_entry_modal.h
 * @brief Reusable PIN entry modal with numeric keypad for PIN set/change/remove flows.
 *
 * Provides a numeric keypad modal similar to the lock screen, but inside a dialog.
 * The caller supplies a heading string and a completion callback that receives the
 * entered PIN (or empty string on cancel).
 *
 * ## Usage:
 * @code
 * PinEntryModal::show_pin_entry("Enter New PIN", [](const std::string& pin) {
 *     if (pin.empty()) return; // cancelled
 *     LockManager::instance().set_pin(pin);
 * });
 * @endcode
 *
 * @pattern One pad open at a time; static XML callbacks find their pad by the widget that fired
 * @threading Main thread only
 */

#pragma once

#include "ui_modal.h"
#include "ui_pin_utils.h"

#include "lvgl/lvgl.h"

#include <functional>
#include <string>

namespace helix::ui {

/**
 * @brief PIN entry modal with numeric keypad.
 *
 * A tap outside the pad does nothing: it would throw away the digits typed so far.
 *
 * Only one pad is open at a time: show_pin_entry() closes any open pad first.
 */
class PinEntryModal : public Modal {
  public:
    HELIX_KIND_TAG(PinEntryModal)

    /// Callback receives entered PIN (or "" on cancel).
    /// Return empty string to accept/dismiss. Return non-empty string to show as
    /// error message and clear the entry for retry.
    using PinCallback = std::function<std::string(const std::string& pin)>;
    /// The same, also told where the PIN came from: Remote when any key of it was pressed
    /// from a browser or `ctl`. For a callback that checks the PIN (LockManager counts
    /// misses per source).
    using SourcedPinCallback =
        std::function<std::string(const std::string& pin, helix::PinSource source)>;

    /**
     * @brief Show a PIN entry dialog with the given heading.
     *
     * Creates the modal on lv_screen_active() and stores the completion callback.
     * On confirm: callback is invoked with the entered PIN string.
     * On cancel:  callback is invoked with an empty string.
     *
     * @param heading Text displayed below the icon (e.g., "Enter New PIN")
     * @param on_complete Callback receiving the PIN or "" on cancel
     */
    static void show_pin_entry(const std::string& heading, PinCallback on_complete);
    static void show_pin_entry(const std::string& heading, SourcedPinCallback on_complete);

    /**
     * @brief Dismiss the active PIN entry modal.
     * Calls the completion callback with an empty string.
     */
    static void dismiss();

    // Called by static XML callbacks — do not call directly
    void on_digit(int digit, helix::PinSource source = helix::PinSource::Local);
    void on_backspace();
    void on_confirm(helix::PinSource source = helix::PinSource::Local);
    void on_cancel() override;

    const char* get_name() const override {
        return "PIN entry";
    }
    const char* component_name() const override {
        return "pin_entry_modal";
    }

    // Registration (called from xml_registration.cpp)
    static void register_callbacks();

  protected:
    void on_backdrop_tap() override {}
    void on_dismissed() override;

  private:
    explicit PinEntryModal(SourcedPinCallback on_complete);

    /// The open pad, or nullptr.
    static PinEntryModal* open_pad();
    void update_dots();
    void clear_digits();
    void show_error(const char* text);
    void hide_error();

    // State
    SourcedPinCallback on_complete_;
    std::string digit_buffer_;
    bool remote_entry_ = false; ///< A digit of digit_buffer_ came from a browser or ctl

    PinDisplay pin_display_{"pin_pad"};

    static constexpr int kMinDigits = 4;
    static constexpr int kMaxDigits = 6;

    // Static XML event callbacks (registered globally)
    static void on_digit_clicked(lv_event_t* e);
    static void on_backspace_clicked(lv_event_t* e);
    static void on_confirm_clicked(lv_event_t* e);
    static void on_cancel_clicked(lv_event_t* e);
};

} // namespace helix::ui
