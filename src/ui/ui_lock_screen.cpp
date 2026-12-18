// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_lock_screen.h"

#include "ui_callback_helpers.h"
#include "ui_event_safety.h"
#include "ui_next_tick.h"
#include "ui_utils.h"

#include "lock_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <lvgl.h>

namespace helix::ui {

// Static callback forward declarations

static void lock_digit_clicked(lv_event_t* e);
static void lock_backspace_clicked(lv_event_t* e);
static void lock_confirm_clicked(lv_event_t* e);

// Singleton

LockScreenOverlay& LockScreenOverlay::instance() {
    static LockScreenOverlay inst;
    return inst;
}

// Public API

bool LockScreenOverlay::is_visible() const {
    return overlay_ != nullptr;
}

void LockScreenOverlay::show() {
    if (is_visible()) {
        spdlog::debug("[LockScreen] Already visible, ignoring show()");
        return;
    }

    spdlog::info("[LockScreen] Showing lock screen");
    create_overlay();
}

void LockScreenOverlay::hide() {
    if (!is_visible()) {
        return;
    }

    spdlog::info("[LockScreen] Hiding lock screen");
    destroy_overlay();
}

// Overlay lifecycle

void LockScreenOverlay::create_overlay() {
    // The lock_screen component is the full-screen root: background, card and
    // keypad, clickable so it absorbs every touch on lv_layer_top()
    pin_display_ = std::make_unique<PinDisplay>("lock_pin", PinDisplay::Keys::CanWait);
    overlay_ =
        static_cast<lv_obj_t*>(lv_xml_create(lv_layer_top(), "lock_screen", pin_display_->attrs()));
    if (!overlay_) {
        spdlog::error("[LockScreen] Failed to create lock_screen component");
        pin_display_.reset();
        return;
    }

    // Bring above all other content on lv_layer_top()
    lv_obj_move_to_index(overlay_, -1);

    clear_digits();
    // A wait from misses elsewhere (Web Setup, Settings, before a restart) shows at once.
    show_wait();

    spdlog::debug("[LockScreen] Overlay created on lv_layer_top()");
}

void LockScreenOverlay::destroy_overlay() {
    if (overlay_) {
        // Cancel pending shake animations to prevent dangling pointer callbacks
        lv_obj_t* dots = helix::ui::find_required(overlay_, "lock_dots_container", "LockScreen");
        if (dots) {
            lv_anim_delete(dots, nullptr);
        }
        // Use lv_obj_delete_async — if called from a next-tick chain (e.g.,
        // on_confirm → hide → destroy_overlay), synchronous deletion can corrupt
        // LVGL's event linked list in lv_event_mark_deleted (#543).
        wait_timer_.reset();
        lv_obj_delete_async(overlay_);
        overlay_ = nullptr;
        pin_display_.reset();
        digit_buffer_.clear();
        remote_entry_ = false;
        spdlog::debug("[LockScreen] Overlay destroyed");
    }
}

// Digit input handling

void LockScreenOverlay::on_digit(int digit, helix::PinSource source) {
    if (!is_visible()) {
        return;
    }

    if (refuse_while_waiting(source)) {
        spdlog::debug("[LockScreen] Digit ignored: waiting out wrong PINs");
        return;
    }

    if (static_cast<int>(digit_buffer_.size()) >= kMaxDigits) {
        spdlog::debug("[LockScreen] Max digits ({}) reached, ignoring", kMaxDigits);
        return;
    }

    digit_buffer_ += static_cast<char>('0' + digit);
    remote_entry_ = remote_entry_ || source == helix::PinSource::Remote;
    spdlog::debug("[LockScreen] Digit entered, buffer length={}", digit_buffer_.size());

    update_dots();
    hide_error();

    // Auto-submit when max digits reached — defer to avoid UB if on_confirm()
    // destroys the overlay while we're still in on_digit()
    if (static_cast<int>(digit_buffer_.size()) == kMaxDigits) {
        const helix::PinSource from = entry_source();
        helix::ui::run_next_tick([from]() { LockScreenOverlay::instance().on_confirm(from); });
    }
}

void LockScreenOverlay::on_backspace(helix::PinSource source) {
    if (!is_visible() || digit_buffer_.empty() || refuse_while_waiting(source)) {
        return;
    }

    digit_buffer_.pop_back();
    spdlog::debug("[LockScreen] Backspace, buffer length={}", digit_buffer_.size());

    update_dots();
    hide_error();
}

void LockScreenOverlay::on_confirm(helix::PinSource source) {
    if (!is_visible() || refuse_while_waiting(source)) {
        return;
    }

    if (static_cast<int>(digit_buffer_.size()) < kMinDigits) {
        spdlog::debug("[LockScreen] PIN too short ({} digits, need {})", digit_buffer_.size(),
                      kMinDigits);
        clear_digits();
        show_error(lv_tr("PIN must be at least 4 digits"));
        return;
    }

    spdlog::debug("[LockScreen] Attempting unlock with {} digit PIN", digit_buffer_.size());

    const helix::PinSource from = source == helix::PinSource::Remote ? source : entry_source();
    const helix::PinAttempt attempt =
        helix::LockManager::instance().try_unlock(digit_buffer_, from);
    if (attempt.result == helix::PinAttempt::Result::Accepted) {
        spdlog::info("[LockScreen] Unlock successful");
        // Defer hide() to avoid deleting objects in input event handler
        helix::ui::run_next_tick([]() { LockScreenOverlay::instance().hide(); });
    } else if (attempt.wait_seconds > 0) {
        spdlog::info("[LockScreen] PIN not taken: {} s to wait", attempt.wait_seconds);
        digit_buffer_.clear();
        remote_entry_ = false;
        update_dots();
        refuse_while_waiting(from);
    } else {
        spdlog::info("[LockScreen] Wrong PIN entered");
        show_error(lv_tr("Wrong PIN"));
        shake_dots();
        // clear_digits() is called from shake_dots() completed callback
    }
}

// Wait after too many wrong PINs

bool LockScreenOverlay::refuse_while_waiting(helix::PinSource source) {
    if (source == helix::PinSource::Local) {
        return show_wait();
    }
    const int wait = helix::LockManager::instance().retry_wait_seconds(source);
    if (wait <= 0) {
        return false;
    }
    show_error(pin_wait_message(wait).c_str());
    return true;
}

bool LockScreenOverlay::show_wait() {
    const int wait = helix::LockManager::instance().retry_wait_seconds(helix::PinSource::Local);
    if (wait <= 0) {
        if (wait_timer_) {
            wait_timer_.reset();
            hide_error();
            if (pin_display_) {
                pin_display_->set_waiting(false);
            }
        }
        return false;
    }
    show_error(pin_wait_message(wait).c_str());
    if (pin_display_) {
        pin_display_->set_waiting(true);
    }
    if (!wait_timer_) {
        wait_timer_.reset(lv_timer_create(
            [](lv_timer_t*) { LockScreenOverlay::instance().show_wait(); }, 1000, nullptr));
    }
    return true;
}

// Dot indicator updates

void LockScreenOverlay::update_dots() {
    if (pin_display_) {
        pin_display_->set_digit_count(static_cast<int>(digit_buffer_.size()));
    }
}

void LockScreenOverlay::clear_digits() {
    digit_buffer_.clear();
    remote_entry_ = false;
    update_dots();
    hide_error();
    spdlog::debug("[LockScreen] Digits cleared");
}

// Error label visibility

void LockScreenOverlay::show_error(const char* text) {
    if (pin_display_) {
        pin_display_->show_error(text);
    }
}

void LockScreenOverlay::hide_error() {
    if (pin_display_) {
        pin_display_->hide_error();
    }
}

// Shake animation on wrong PIN

void LockScreenOverlay::shake_dots() {
    if (!overlay_) {
        return;
    }

    lv_obj_t* dots = helix::ui::find_required(overlay_, "lock_dots_container", "LockScreen");
    if (!dots) {
        // Still clear digits after a delay
        helix::ui::run_next_tick([]() { LockScreenOverlay::instance().clear_digits(); });
        return;
    }

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, dots);
    lv_anim_set_values(&a, -10, 10);
    lv_anim_set_duration(&a, 100);
    lv_anim_set_repeat_count(&a, 3);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_set_exec_cb(&a, [](void* obj, int32_t v) {
        lv_obj_set_style_translate_x(static_cast<lv_obj_t*>(obj), v, LV_PART_MAIN);
    });
    lv_anim_set_completed_cb(&a, [](lv_anim_t* anim) {
        // Reset translate after shake
        lv_obj_set_style_translate_x(static_cast<lv_obj_t*>(anim->var), 0, LV_PART_MAIN);
        // Clear digit buffer after animation — deferred so it runs on main thread
        helix::ui::run_next_tick([]() { LockScreenOverlay::instance().clear_digits(); });
    });
    lv_anim_start(&a);

    spdlog::debug("[LockScreen] Shake animation started");
}

// Static XML event callbacks

/**
 * Handles digit button clicks for all 10 digit buttons (0-9).
 * Parses the digit from the button name: "lock_digit_N" → N.
 */
static void lock_digit_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("lock_digit_clicked");

    const int digit = key_digit(e);
    if (digit < 0) {
        return;
    }
    LockScreenOverlay::instance().on_digit(digit, pin_input_source());

    LVGL_SAFE_EVENT_CB_END();
}

static void lock_backspace_clicked(lv_event_t* e) {
    (void)e;
    LVGL_SAFE_EVENT_CB_BEGIN("lock_backspace_clicked");
    LockScreenOverlay::instance().on_backspace(pin_input_source());
    LVGL_SAFE_EVENT_CB_END();
}

static void lock_confirm_clicked(lv_event_t* e) {
    (void)e;
    LVGL_SAFE_EVENT_CB_BEGIN("lock_confirm_clicked");
    LockScreenOverlay::instance().on_confirm(pin_input_source());
    LVGL_SAFE_EVENT_CB_END();
}

// Registration helper — called from xml_registration.cpp

void register_lock_screen_callbacks() {
    register_xml_callbacks({
        {"lock_digit_clicked", lock_digit_clicked},
        {"lock_backspace_clicked", lock_backspace_clicked},
        {"lock_confirm_clicked", lock_confirm_clicked},
    });
}

} // namespace helix::ui
