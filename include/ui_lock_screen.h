// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_timer_guard.h"

#include "lock_manager.h"

#include <lvgl.h>
#include <string>

namespace helix::ui {

/**
 * @brief Full-screen PIN entry overlay for the lock screen feature.
 *
 * Creates a blocking overlay on lv_layer_top() that presents a numeric keypad
 * for PIN verification. Absorbs all touch events except the E-Stop FAB.
 *
 * Usage:
 *   LockScreenOverlay::instance().show();   // Display the lock screen
 *   LockScreenOverlay::instance().hide();   // Dismiss (called after successful unlock)
 *
 * Callbacks (registered in xml_registration.cpp):
 *   lock_digit_clicked, lock_backspace_clicked, lock_confirm_clicked
 */
class LockScreenOverlay {
  public:
    static LockScreenOverlay& instance();

    /** Show the lock screen overlay. No-op if already visible. */
    void show();

    /** Hide and destroy the overlay. No-op if not visible. */
    void hide();

    /** Returns true if the overlay is currently displayed. */
    bool is_visible() const;

    // Called from static XML event callbacks
    // @p source is where the key press came from; a PIN with any remote key is Remote.
    void on_digit(int digit, helix::PinSource source = helix::PinSource::Local);
    void on_backspace(helix::PinSource source = helix::PinSource::Local);
    void on_confirm(helix::PinSource source = helix::PinSource::Local);

    // Public so the animation completed callback can call it
    void clear_digits();

  private:
    LockScreenOverlay() = default;

    void create_overlay();
    void destroy_overlay();
    void update_dots();
    void shake_dots();
    void show_error(const char* text = nullptr);
    void hide_error();
    /// Shows the time left of a wait after too many wrong PINs, ticking each second until
    /// it ends, with the keys disabled; true while one runs.
    bool show_wait();
    /// Shows every keypad key disabled, or enabled again.
    void set_keys_disabled(bool disabled);
    /// True, with the wait shown, while @p source's wait runs. A local wait also shows
    /// the keys disabled; a remote one never does, so the owner can still type.
    bool refuse_while_waiting(helix::PinSource source);
    /// Where the digits typed so far came from.
    helix::PinSource entry_source() const {
        return remote_entry_ ? helix::PinSource::Remote : helix::PinSource::Local;
    }

    lv_obj_t* overlay_ = nullptr;
    LvglTimerGuard wait_timer_; ///< 1 Hz while a wait shows
    std::string digit_buffer_;
    bool remote_entry_ = false; ///< A digit of digit_buffer_ came from a browser or ctl

    static constexpr int kMaxDigits = 6;
    static constexpr int kMinDigits = 4;
};

/**
 * @brief Register lock screen XML event callbacks with LVGL.
 * Called from xml_registration.cpp during startup.
 */
void register_lock_screen_callbacks();

} // namespace helix::ui
