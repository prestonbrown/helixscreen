// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_keyboard_manager.h"
#include "ui_text_edit_menu.h"

#include "../../lib/lvgl/src/indev/lv_indev_private.h"
#include "../../lib/lvgl/src/widgets/buttonmatrix/lv_buttonmatrix_private.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "lvgl/lvgl.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../catch_amalgamated.hpp"

// The long-press popup on the on-screen keyboard: what it shows, where it
//        sits, and which character a release over it types.
//
// Drives the real keyboard through the press, long-press and release events a
// pointer delivers, with a test pointer device carrying the touch position, and
// finds the popup by its widget name.

using helix::DisplaySettingsManager;

namespace {

constexpr const char* kPopupName = "keyboard_alt_popup";

void no_read(lv_indev_t*, lv_indev_data_t*) {}

/// Shows the process-wide keyboard for one textarea, with animations off so the
/// keyboard sits at its final position, and a pointer device whose position the
/// test sets. Everything is put back afterwards.
struct ScopedKeyboardPress {
    lv_obj_t* textarea = nullptr;
    lv_indev_t* pointer = nullptr;
    bool prior_animations = false;

    explicit ScopedKeyboardPress(lv_obj_t* parent) {
        auto& settings = DisplaySettingsManager::instance();
        prior_animations = settings.get_animations_enabled();
        settings.set_animations_enabled(false);
        release_keyboard();
        KeyboardManager::instance().init(parent);

        textarea = lv_textarea_create(parent);
        lv_textarea_set_one_line(textarea, true);
        lv_obj_set_size(textarea, 120, 32);
        lv_obj_set_pos(textarea, 4, 4);
        KeyboardManager::instance().register_textarea(textarea);
        KeyboardManager::instance().show(textarea);
        lv_obj_update_layout(lv_screen_active());

        pointer = lv_indev_create();
        lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(pointer, no_read);
    }
    ~ScopedKeyboardPress() {
        lv_indev_delete(pointer);
        release_keyboard();
        lv_obj_delete(textarea);
        DisplaySettingsManager::instance().set_animations_enabled(prior_animations);
    }

    static void release_keyboard() {
        KeyboardManager::instance().reset();
        helix::ui::UpdateQueue::instance().drain();
    }

    lv_obj_t* keyboard() const {
        return KeyboardManager::instance().get_instance();
    }

    /// Button id of the key labelled @p text, or UINT32_MAX.
    uint32_t key_id(const char* text) const {
        for (uint32_t id = 0; id < 200; ++id) {
            const char* t = lv_buttonmatrix_get_button_text(keyboard(), id);
            if (t == nullptr) {
                break;
            }
            if (std::strcmp(t, text) == 0) {
                return id;
            }
        }
        return UINT32_MAX;
    }

    void point_at(lv_point_t p) {
        pointer->pointer.act_point = p;
    }

    /// Press the middle of key @p id and hold it until the long-press fires.
    void long_press(uint32_t id) {
        const lv_area_t a = key_area(id);
        point_at({(a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2});
        lv_buttonmatrix_set_selected_button(keyboard(), id);
        lv_obj_send_event(keyboard(), LV_EVENT_PRESSED, pointer);
        lv_obj_send_event(keyboard(), LV_EVENT_LONG_PRESSED, pointer);
    }

    void release_at(lv_point_t at) {
        point_at(at);
        lv_obj_send_event(keyboard(), LV_EVENT_RELEASED, pointer);
    }

    /// Absolute rect of key @p id as the matrix lays it out.
    lv_area_t key_area(uint32_t id) const {
        lv_obj_update_layout(keyboard());
        auto* btnm = reinterpret_cast<lv_buttonmatrix_t*>(keyboard());
        lv_area_t coords;
        lv_obj_get_coords(keyboard(), &coords);
        lv_area_t a = btnm->button_areas[id];
        lv_area_move(&a, coords.x1, coords.y1);
        return a;
    }

    std::string typed() const {
        return lv_textarea_get_text(textarea);
    }
};

lv_area_t coords_of(lv_obj_t* obj) {
    lv_obj_update_layout(obj);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a;
}

lv_point_t center_of(const lv_area_t& a) {
    return {(a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2};
}

lv_obj_t* find_popup() {
    return lv_obj_find_by_name(lv_screen_active(), kPopupName);
}

/// The popup is gone or on its way out (deletion is deferred past the event).
bool popup_dismissed() {
    lv_obj_t* popup = find_popup();
    return popup == nullptr || lv_obj_is_hidden(popup);
}

/// The characters the popup shows, left to right.
std::string popup_chars(lv_obj_t* popup) {
    std::string out;
    const uint32_t n = lv_obj_get_child_count(popup);
    for (uint32_t i = 0; i < n; ++i) {
        lv_obj_t* cell = lv_obj_get_child(popup, static_cast<int32_t>(i));
        out += lv_label_get_text(cell);
    }
    return out;
}

/// Rebuilds a key's alternate order from @p order, so a test that promotes a
/// character leaves the next test the order it found.
void restore_order(char key, const std::string& order) {
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        KeyboardManager::instance().promote_alternative(key, *it);
    }
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Keyboard popup: a long-press shows the key's alternates",
                 "[keyboard][keyboard_popup]") {
    constexpr int32_t w = 480;
    constexpr int32_t h = 272;
    const char* key = GENERATE("q", ","); // the edge key, and a key with three alternates
    CAPTURE(key);
    ScopedResolution res(lv_display_get_default(), w, h);
    lv_obj_set_size(test_screen(), w, h);
    ScopedKeyboardPress kb(test_screen());

    const uint32_t id = kb.key_id(key);
    REQUIRE(id != UINT32_MAX);
    const std::string order = KeyboardManager::instance().find_alternatives(key[0]);
    REQUIRE_FALSE(order.empty());

    REQUIRE(find_popup() == nullptr);
    kb.long_press(id);
    lv_obj_t* popup = find_popup();
    REQUIRE(popup != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(popup));

    // One cell per alternate, in the key's current order, left to right inside
    // the popup.
    CHECK(popup_chars(popup) == order);
    const lv_area_t p = coords_of(popup);
    const uint32_t n = lv_obj_get_child_count(popup);
    int32_t prev_center = INT32_MIN;
    for (uint32_t i = 0; i < n; ++i) {
        const lv_area_t c = coords_of(lv_obj_get_child(popup, static_cast<int32_t>(i)));
        CHECK(c.x1 >= p.x1);
        CHECK(c.x2 <= p.x2);
        CHECK(center_of(c).x > prev_center);
        prev_center = center_of(c).x;
    }

    // Wholly on screen, and above the key it came from.
    CHECK(p.x1 >= 0);
    CHECK(p.x2 < w);
    CHECK(p.y1 >= 0);
    const lv_area_t k = kb.key_area(id);
    CHECK(p.y2 < k.y1);

    // Centered on the key unless that would push it off an edge.
    const bool clamped = p.x1 == 0 || p.x2 == w - 1;
    if (!clamped) {
        CHECK(std::abs(center_of(p).x - center_of(k).x) <= 1);
    }

    // Letting go away from the popup and the key cancels: nothing typed.
    kb.release_at({w / 2, 0});
    CHECK(popup_dismissed());
    CHECK(kb.typed().empty());
    process_lvgl(20);
    CHECK(find_popup() == nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Keyboard popup: a release types the cell under it, or the key's default",
                 "[keyboard][keyboard_popup]") {
    ScopedKeyboardPress kb(test_screen());

    const std::string order = KeyboardManager::instance().find_alternatives(',');
    REQUIRE(order.size() == 3);
    const uint32_t comma = kb.key_id(",");
    REQUIRE(comma != UINT32_MAX);

    kb.long_press(comma);
    lv_obj_t* popup = find_popup();
    REQUIRE(popup != nullptr);
    REQUIRE(lv_obj_get_child_count(popup) == 3);

    // Slide onto the last cell and let go: that character becomes the default.
    kb.release_at(center_of(coords_of(lv_obj_get_child(popup, 2))));
    CHECK(kb.typed() == std::string(1, order[2]));
    CHECK(KeyboardManager::instance().find_alternatives(',')[0] == order[2]);
    CHECK(popup_dismissed());
    process_lvgl(20);

    kb.long_press(comma);
    REQUIRE(find_popup() != nullptr);
    kb.release_at(center_of(kb.key_area(comma)));
    CHECK(kb.typed() == std::string(2, order[2]));
    CHECK(popup_dismissed());
    process_lvgl(20);

    restore_order(',', order);
    REQUIRE(std::string(KeyboardManager::instance().find_alternatives(',')) == order);
}

// Typed characters must never reach the log ring buffer.
//
// tail_ring_buffer() is uploaded verbatim as the debug bundle's log_tail, and
// the ring retains DEBUG regardless of the user's configured verbosity — see
// test_log_capture.cpp, which pins that behaviour deliberately. Anything
// logged at debug on a keypress therefore leaves the device inside an artifact
// the user shares in a public channel.
//
// WiFi passphrases are typed on this keyboard (ui_xml/wifi_password_modal.xml
// and hidden_network_overlay.xml both route through <text_input password_mode>),
// so two properties have to hold:
//
//   1. No log line carries the character a key emits, in any field.
//   2. Per-keystroke chatter does not evict the diagnostic window it shares
//      with every other subsystem — a bundle collected after the user typed a
//      bug report must still contain the state that explains the bug.
//
// The cases read the log through a helix::LogCapture held at the ring's debug
// floor, so they see exactly the lines a bundle would carry.

namespace {

/// Owns the process-wide KeyboardManager for the duration of one test.
///
/// KeyboardManager::keyboard_ is cleared only by reset(): nothing nulls it when
/// the widget's parent dies, because — unlike a registered textarea — the
/// keyboard itself carries no LV_EVENT_DELETE hook. A test that init()s onto the
/// fixture screen and walks away therefore hands the next test a singleton
/// pointing at freed memory, and reset() then runs lv_anim_delete() on it.
///
/// Declared before any widget the test creates, so it tears down first. Both
/// ends drain the UpdateQueue because reset() deletes via safe_delete_deferred().
struct ScopedKeyboard {
    explicit ScopedKeyboard(lv_obj_t* parent) {
        release();
        KeyboardManager::instance().init(parent);
    }
    ~ScopedKeyboard() {
        release();
    }

    ScopedKeyboard(const ScopedKeyboard&) = delete;
    ScopedKeyboard& operator=(const ScopedKeyboard&) = delete;

    static void release() {
        KeyboardManager::instance().reset();
        helix::ui::UpdateQueue::instance().drain();
    }
};

/// Button id of the key that emits `want`, or UINT32_MAX if the layout has none.
uint32_t find_key(lv_obj_t* kb, char want) {
    for (uint32_t id = 0; id < 64; ++id) {
        const char* text = lv_buttonmatrix_get_button_text(kb, id);
        if (text && text[0] == want && text[1] == '\0') {
            return id;
        }
    }
    return UINT32_MAX;
}

/// Drive a real press/release of `btn_id` through the keyboard's own handlers.
void press(lv_obj_t* kb, uint32_t btn_id) {
    lv_buttonmatrix_set_selected_button(kb, btn_id);
    lv_obj_send_event(kb, LV_EVENT_PRESSED, nullptr);
    lv_obj_send_event(kb, LV_EVENT_RELEASED, nullptr);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Keyboard: typing leaves nothing in the log ring buffer",
                 "[ui][keyboard][security][log_ring]") {
    ScopedKeyboard keyboard_guard(test_screen());
    lv_obj_t* kb = KeyboardManager::instance().get_instance();
    REQUIRE(kb != nullptr);

    helix::LogCapture log(2000, spdlog::level::debug);
    // The floor the production ring reads at: a bundle carries debug and above.
    REQUIRE(spdlog::get_level() == spdlog::level::debug);

    // Digits and symbols live on other layers; 'g' carries an alternate, the path most likely
    // to log a character.
    REQUIRE(find_key(kb, 'g') != UINT32_MAX);
    const std::string secret = "correcthorsebatterystapling";
    size_t typed = 0;
    for (char c : secret) {
        const uint32_t id = find_key(kb, c);
        if (id != UINT32_MAX) {
            press(kb, id);
            ++typed;
        }
    }
    REQUIRE(typed >= secret.size() - 2); // the layout must carry these keys

    const std::string tail = log.text();
    INFO("ring buffer after typing " << typed << " characters:\n" << tail.substr(0, 4000));
    for (char c : secret) {
        const std::string quoted = std::string("'") + c + "'";
        INFO("character " << c << " leaked as " << quoted);
        REQUIRE(tail.find(quoted) == std::string::npos);
    }
    CHECK(tail.find("pressed_char") == std::string::npos);
    // Per-keystroke lines would evict the diagnostics a bundle is collected for.
    CHECK(tail.find("[KeyboardManager]") == std::string::npos);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Keyboard: password context is detected from the live textarea",
                 "[ui][keyboard][security]") {
    ScopedKeyboard keyboard_guard(test_screen());

    lv_obj_t* plain = lv_textarea_create(test_screen());
    lv_obj_t* secret = lv_textarea_create(test_screen());
    lv_textarea_set_password_mode(secret, true);

    KeyboardManager::instance().register_textarea(plain);
    KeyboardManager::instance().register_textarea_ex(secret, true);

    KeyboardManager::instance().show(plain);
    REQUIRE_FALSE(KeyboardManager::instance().is_password_context());

    KeyboardManager::instance().show(secret);
    REQUIRE(KeyboardManager::instance().is_password_context());

    // password_mode can be toggled at runtime by a "show password" control, so
    // the answer must track the widget's current state rather than a value
    // latched at registration.
    lv_textarea_set_password_mode(secret, false);
    REQUIRE_FALSE(KeyboardManager::instance().is_password_context());
    // Declared a password field, it stays secret to the clipboard once unmasked.
    CHECK(helix::ui::is_secret_field(secret));

    KeyboardManager::instance().show(nullptr);
    REQUIRE_FALSE(KeyboardManager::instance().is_password_context());
}
