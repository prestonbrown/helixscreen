// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_fonts.h"
#include "ui_keyboard_manager.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "keyboard_layout_provider.h"
#include "keyboard_shortcuts.h"
#include "lvgl.h"
#include "lvgl/lvgl.h"

#include <algorithm>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// The on-screen keyboard lifts the page so the focused field stays above
//        it, including when focus moves between fields while the keyboard is up.

using helix::DisplaySettingsManager;

namespace {

/// Owns the process-wide KeyboardManager, an input group and the animation
/// setting for one test, and puts all of them back afterwards.
struct ScopedAnimatedKeyboard {
    lv_group_t* group = nullptr;
    lv_group_t* prior_default = nullptr;
    bool prior_animations = false;

    explicit ScopedAnimatedKeyboard(lv_obj_t* parent) {
        auto& settings = DisplaySettingsManager::instance();
        prior_animations = settings.get_animations_enabled();
        settings.set_animations_enabled(true);
        prior_default = lv_group_get_default();
        group = lv_group_create();
        lv_group_set_default(group);
        release_keyboard();
        KeyboardManager::instance().init(parent);
    }
    ~ScopedAnimatedKeyboard() {
        release_keyboard();
        DisplaySettingsManager::instance().set_animations_enabled(prior_animations);
        lv_group_set_default(prior_default);
        lv_group_delete(group);
    }

    static void release_keyboard() {
        KeyboardManager::instance().reset();
        helix::ui::UpdateQueue::instance().drain();
    }
};

/// A registered one-line field at (x, y) inside @p parent.
lv_obj_t* make_field(lv_obj_t* parent, int32_t x, int32_t y) {
    lv_obj_t* ta = lv_textarea_create(parent);
    lv_textarea_set_one_line(ta, true);
    lv_obj_set_size(ta, 76, 31);
    lv_obj_set_pos(ta, x, y);
    KeyboardManager::instance().register_textarea(ta);
    return ta;
}

int32_t bottom_of(lv_obj_t* obj) {
    lv_obj_update_layout(obj);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a.y2;
}

int32_t top_edge_of(lv_obj_t* obj) {
    lv_obj_update_layout(obj);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a.y1;
}

int32_t keyboard_top() {
    lv_obj_t* kb = KeyboardManager::instance().get_instance();
    lv_obj_update_layout(kb);
    lv_area_t a;
    lv_obj_get_coords(kb, &a);
    return a.y1;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Moving focus between low fields keeps the new field above the keyboard",
                 "[keyboard][keyboard_avoidance]") {
    auto [w, h] =
        GENERATE(std::pair<int32_t, int32_t>{480, 320}, std::pair<int32_t, int32_t>{800, 480});
    CAPTURE(w, h);
    ScopedResolution res(lv_display_get_default(), w, h);
    lv_obj_set_size(test_screen(), w, h);
    ScopedAnimatedKeyboard kb(test_screen());

    // A full-screen overlay with two fields on one row near its bottom edge, the
    // way the slot editor lays out its weight fields.
    lv_obj_t* overlay = lv_obj_create(test_screen());
    lv_obj_set_size(overlay, w, h);
    lv_obj_set_pos(overlay, 0, 0);
    const int32_t row_y = h - 50;
    lv_obj_t* remaining = make_field(overlay, 10, row_y);
    lv_obj_t* spool_weight = make_field(overlay, 100, row_y);
    lv_obj_update_layout(test_screen());

    lv_group_focus_obj(remaining);
    process_lvgl(400);
    REQUIRE(KeyboardManager::instance().is_visible());
    REQUIRE(bottom_of(remaining) < keyboard_top());

    // A tap on the neighbouring field defocuses the first (hide) and focuses the
    // second (show) in one input event, with the page still lifted.
    lv_group_focus_obj(spool_weight);
    process_lvgl(400);
    REQUIRE(KeyboardManager::instance().is_visible());
    CHECK(bottom_of(spool_weight) < keyboard_top());

    // Closing the keyboard puts the page back where it was.
    KeyboardManager::instance().hide();
    process_lvgl(400);
    lv_obj_update_layout(overlay);
    CHECK(lv_obj_get_y(overlay) == 0);

    lv_obj_delete(overlay);
}

TEST_CASE_METHOD(LVGLUITestFixture, "A field's reveal target is lifted above the keyboard with it",
                 "[keyboard][keyboard_avoidance]") {
    auto [w, h] =
        GENERATE(std::pair<int32_t, int32_t>{480, 320}, std::pair<int32_t, int32_t>{800, 480});
    CAPTURE(w, h);
    ScopedResolution res(lv_display_get_default(), w, h);
    lv_obj_set_size(test_screen(), w, h);
    ScopedAnimatedKeyboard kb(test_screen());

    lv_obj_t* page = lv_obj_create(test_screen());
    lv_obj_set_size(page, w, h);
    lv_obj_set_pos(page, 0, 0);
    lv_obj_t* reveal = lv_obj_create(page);
    lv_obj_set_size(reveal, 120, 52);

    SECTION("a row below the field comes up with it") {
        // The field alone clears the keyboard; the row under it does not.
        lv_obj_t* field = make_field(page, 10, h / 2 - 70);
        lv_obj_set_pos(reveal, 10, h / 2 - 30);
        KeyboardManager::instance().set_reveal_target(field, reveal);
        lv_obj_update_layout(test_screen());

        lv_group_focus_obj(field);
        process_lvgl(400);
        REQUIRE(KeyboardManager::instance().is_visible());
        CHECK(bottom_of(reveal) < keyboard_top());
        CHECK(top_edge_of(field) >= 0);
    }

    SECTION("the field itself never leaves the top of the screen") {
        lv_obj_t* field = make_field(page, 10, 30);
        lv_obj_set_pos(reveal, 10, h - 60);
        KeyboardManager::instance().set_reveal_target(field, reveal);
        lv_obj_update_layout(test_screen());

        lv_group_focus_obj(field);
        process_lvgl(400);
        REQUIRE(KeyboardManager::instance().is_visible());
        CHECK(top_edge_of(field) >= 0);
        CHECK(bottom_of(field) < keyboard_top());
    }

    lv_obj_delete(page);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Every tap on a field raises the keyboard, page left alone",
                 "[keyboard][keyboard_avoidance]") {
    ScopedAnimatedKeyboard scoped(test_screen());
    if (GENERATE(false, true)) {
        lv_group_set_default(nullptr); // a touch-only device has no input group
    }
    UITest::init(test_screen());
    auto& keyboard = KeyboardManager::instance();
    // A screen child resting below the top on purpose.
    lv_obj_t* placed = lv_obj_create(test_screen());
    lv_obj_set_y(placed, 37);
    lv_obj_t* high = make_field(test_screen(), 10, 10);

    // Closing the keyboard leaves the field focused. The third tap lands mid slide-out.
    for (int tap = 1; tap <= 3; ++tap) {
        CAPTURE(tap);
        REQUIRE(UITest::click(high));
        process_lvgl(400);
        REQUIRE(keyboard.is_visible());
        REQUIRE(bottom_of(high) < keyboard_top());
        CHECK((tap > 1 || top_edge_of(placed) == 37));
        keyboard.hide();
        process_lvgl(tap == 2 ? 0 : 400);
        CHECK(keyboard.is_visible() == (tap == 2)); // no reopening by itself
    }

    UITest::cleanup();
    lv_obj_delete(high);
    lv_obj_delete(placed);
}

TEST_CASE_METHOD(LVGLUITestFixture, "A focused textarea deleted hides the keyboard and says so",
                 "[keyboard][1983]") {
    ScopedAnimatedKeyboard scoped(test_screen());
    lv_obj_t* textarea = lv_textarea_create(test_screen());
    auto& keyboard = KeyboardManager::instance();
    // Outside any group, so no DEFOCUSED arrives: only the delete hook can hide it.
    lv_group_t* group = lv_group_get_default();
    lv_group_set_default(nullptr);
    keyboard.register_textarea(textarea);
    lv_group_set_default(group);
    keyboard.show(textarea);
    REQUIRE(keyboard.is_visible());
    CHECK(DisplaySettingsManager::instance().soft_keyboard_visible());

    lv_obj_delete(textarea);
    process_lvgl(400);

    CHECK_FALSE(keyboard.is_visible());
    CHECK_FALSE(DisplaySettingsManager::instance().soft_keyboard_visible());
}

// Containment tests for on-screen keyboard alternate-character hints
//
// The keyboard draws a small glyph in each key's top-right corner showing the
// character you get by long-pressing it. Key sizes vary enormously — a 2-unit
// "?123" next to a 12-unit spacebar, across breakpoints from micro panels to
// 1024px displays — so the hint must be placed against the key's real rect and
// must never spill onto a neighbouring key.
//
// These call the real KeyboardManager::compute_hint_area. It is static and takes
// plain geometry, so no keyboard widget or LVGL display is constructed.

namespace {

lv_area_t make_area(int32_t x1, int32_t y1, int32_t w, int32_t h) {
    // LVGL areas are inclusive on both edges.
    lv_area_t a;
    a.x1 = x1;
    a.y1 = y1;
    a.x2 = x1 + w - 1;
    a.y2 = y1 + h - 1;
    return a;
}

// TEST_MIRROR_OK: contains() is a one-line assertion utility (area containment), not logic
// under test
bool contains(const lv_area_t& outer, const lv_area_t& inner) {
    return inner.x1 >= outer.x1 && inner.y1 >= outer.y1 && inner.x2 <= outer.x2 &&
           inner.y2 <= outer.y2;
}

} // namespace

TEST_CASE("Keyboard hint: never escapes the key at any realistic size", "[ui][keyboard_hint]") {
    // The invariant that matters. Sweeps key widths from a cramped micro-breakpoint
    // key up to a full-width spacebar, key heights across every row height we ship,
    // and glyph sizes spanning font_xs at every DPI. Either the call refuses, or the
    // rect it produces is fully inside the key. There is no third outcome.
    const std::vector<int32_t> widths = {4, 8, 12, 16, 20, 24, 32, 40, 56, 64, 80, 120, 200, 420};
    const std::vector<int32_t> heights = {6, 10, 14, 18, 24, 30, 36, 48, 60, 72};
    const std::vector<int32_t> glyphs = {4, 6, 8, 9, 10, 12, 14, 16, 20};

    // Offset origin: real keys are never at (0,0), and an anchoring bug that
    // happens to work at the origin must still be caught.
    const int32_t ox = 137;
    const int32_t oy = 291;

    size_t fitted = 0;
    size_t refused = 0;

    for (int32_t w : widths) {
        for (int32_t h : heights) {
            for (int32_t g : glyphs) {
                lv_area_t btn = make_area(ox, oy, w, h);
                lv_area_t hint{};
                const int32_t gw = (g * 9) / 10; // hint_w is 0.9 * hint_h in the caller

                if (KeyboardManager::compute_hint_area(btn, gw, g, &hint)) {
                    INFO("key " << w << "x" << h << " glyph " << gw << "x" << g);
                    REQUIRE(contains(btn, hint));
                    fitted++;
                } else {
                    refused++;
                }
            }
        }
    }

    // Guard against a vacuous pass: the sweep must actually exercise both branches.
    REQUIRE(fitted > 0);
    REQUIRE(refused > 0);
}

namespace {

struct Layout {
    const char* name;
    keyboard_layout_mode_t mode;
    bool caps;
    const char* letters;
    const char* shift;
    std::vector<const char*> mode_keys;
};

const Layout kLayouts[] = {
    {"lowercase",
     KEYBOARD_LAYOUT_ALPHA_LC,
     false,
     "abcdefghijklmnopqrstuvwxyz",
     ICON_KEYBOARD_SHIFT,
     {"?123"}},
    {"one-shot shift",
     KEYBOARD_LAYOUT_ALPHA_UC,
     false,
     "ABCDEFGHIJKLMNOPQRSTUVWXYZ",
     ICON_KEYBOARD_SHIFT,
     {"?123"}},
    {"caps lock",
     KEYBOARD_LAYOUT_ALPHA_UC,
     true,
     "ABCDEFGHIJKLMNOPQRSTUVWXYZ",
     ICON_KEYBOARD_CAPS,
     {"?123"}},
    {"numbers",
     KEYBOARD_LAYOUT_NUMBERS_SYMBOLS,
     false,
     "0123456789-/:;()$&@*.,?!\"_",
     nullptr,
     {"#+=", "XYZ"}},
    {"symbols", KEYBOARD_LAYOUT_ALT_SYMBOLS, false, "[]{}#%^+=_\\|`~<>';", nullptr, {"123", "XYZ"}},
};

std::vector<std::string> keys_of(const Layout& layout) {
    const char* const* map = keyboard_layout_get_map(layout.mode, layout.caps);
    std::vector<std::string> keys;
    for (size_t i = 0; map[i][0] != '\0'; i++) {
        if (strcmp(map[i], "\n") != 0) {
            keys.emplace_back(map[i]);
        }
    }
    return keys;
}

} // namespace

TEST_CASE("Keyboard Layout: every character is typable and only control keys are non-printing",
          "[ui][layout]") {
    std::string typable;
    for (const Layout& layout : kLayouts) {
        INFO(layout.name);
        const std::vector<std::string> keys = keys_of(layout);
        const lv_buttonmatrix_ctrl_t* ctrl = keyboard_layout_get_ctrl_map(layout.mode);
        auto has = [&](const std::string& key) {
            return std::find(keys.begin(), keys.end(), key) != keys.end();
        };
        for (const char* c = layout.letters; *c != '\0'; ++c) {
            CAPTURE(*c);
            CHECK(has(std::string(1, *c)));
            typable += *c;
        }

        std::vector<std::string> control = {ICON_KEYBOARD_CLOSE, ICON_KEYBOARD_RETURN,
                                            ICON_BACKSPACE};
        control.insert(control.end(), layout.mode_keys.begin(), layout.mode_keys.end());
        if (layout.shift != nullptr) {
            control.emplace_back(layout.shift);
        }
        for (const std::string& key : control) {
            CAPTURE(key);
            CHECK(has(key));
        }
        CHECK(has(keyboard_layout_get_spacebar_text()));
        for (size_t i = 0; i < keys.size(); ++i) {
            CAPTURE(keys[i]);
            CHECK(((ctrl[i] & LV_BUTTONMATRIX_CTRL_CUSTOM_1) != 0) ==
                  (std::find(control.begin(), control.end(), keys[i]) != control.end()));
        }
    }
    // A WiFi password may hold any printable ASCII character.
    for (char c = '!'; c <= '~'; ++c) {
        CAPTURE(c);
        CHECK(typable.find(c) != std::string::npos);
    }
}

// Installing a layout (prestonbrown/helixscreen#1884)

TEST_CASE_METHOD(LVGLTestFixture,
                 "Keyboard Layout: the popover setting decides the preview bubbles",
                 "[ui][layout][keyboard_popover]") {
    lv_obj_t* kb = lv_keyboard_create(lv_screen_active());

    for (const bool popovers : {false, true}) {
        lv_keyboard_set_popovers(kb, popovers);
        for (const Layout& layout : kLayouts) {
            INFO(layout.name << " popovers " << popovers);
            keyboard_layout_apply(kb, layout.mode, layout.caps);
            const lv_buttonmatrix_ctrl_t* ctrl = keyboard_layout_get_ctrl_map(layout.mode);
            const size_t buttons = keys_of(layout).size();
            size_t popover_keys = 0;
            for (uint32_t i = 0; i < buttons; ++i) {
                CAPTURE(i);
                const bool wants = (ctrl[i] & LV_BUTTONMATRIX_CTRL_POPOVER) != 0;
                popover_keys += wants;
                CHECK(lv_buttonmatrix_has_button_ctrl(kb, i, LV_BUTTONMATRIX_CTRL_POPOVER) ==
                      (popovers && wants));
                if (wants && !popovers) {
                    // Still types on release, so a long press can offer alternates first.
                    CHECK(lv_buttonmatrix_has_button_ctrl(kb, i, LV_BUTTONMATRIX_CTRL_CLICK_TRIG));
                }
            }
            CHECK(popover_keys > 0);
        }
    }
    lv_obj_delete(kb);
}

using namespace helix::input;

TEST_CASE("KeyboardShortcuts fire once per press, subject to condition and modifier",
          "[keyboard][input]") {
    KeyboardShortcuts shortcuts;
    int plain = 0, other = 0, gated = 0, combo = 0;
    bool enabled = false;
    shortcuts.register_key(10, [&plain] { plain++; });
    shortcuts.register_key(20, [&other] { other++; });
    shortcuts.register_key_if(30, [&gated] { gated++; }, [&enabled] { return enabled; });
    shortcuts.register_combo(0x0400, 40, [&combo] { combo++; }); // KMOD_LGUI

    const auto press = [&shortcuts](std::set<int> keys, int modifiers = 0) {
        shortcuts.process([&keys](int scancode) { return keys.count(scancode) != 0; }, modifiers);
    };

    press({10});
    press({10}); // held: no repeat
    CHECK(plain == 1);
    CHECK(other == 0);
    press({});
    press({10, 20});
    CHECK(plain == 2);
    CHECK(other == 1);

    press({30});
    CHECK(gated == 0);
    press({});
    enabled = true; // the condition is read on each press
    press({30});
    CHECK(gated == 1);

    press({40});
    press({}, 0x0400);
    CHECK(combo == 0);
    press({40}, 0x0400);
    CHECK(combo == 1);
    press({});
    press({40}, 0x0400 | 0x0001); // extra modifiers still match
    CHECK(combo == 2);

    press({});
    press({10});
    shortcuts.clear();
    press({});
    press({10});
    CHECK(plain == 3);
    // A binding registered while its key is held starts unpressed, so it fires.
    shortcuts.register_key(10, [&plain] { plain++; });
    press({10});
    CHECK(plain == 4);
}

// The on-screen keyboard stays down while a hardware keyboard is attached
//        and the user asked for that, and typing still reaches the focused field
//        (prestonbrown/helixscreen#1572).

namespace {

/// Owns the process-wide KeyboardManager and the two inputs of the policy for
/// one test, and puts all of them back afterwards.
struct ScopedKeyboardPolicy {
    lv_group_t* group = nullptr;
    lv_group_t* prior_default = nullptr;
    bool prior_hide = false;
    bool prior_present = false;

    explicit ScopedKeyboardPolicy(lv_obj_t* parent) {
        auto& settings = DisplaySettingsManager::instance();
        prior_hide = settings.get_hide_keyboard_with_hardware();
        prior_present = settings.hardware_keyboard_present();
        prior_default = lv_group_get_default();
        group = lv_group_create();
        lv_group_set_default(group);
        release_keyboard();
        KeyboardManager::instance().init(parent);
    }
    ~ScopedKeyboardPolicy() {
        release_keyboard();
        auto& settings = DisplaySettingsManager::instance();
        settings.set_hide_keyboard_with_hardware(prior_hide);
        settings.set_hardware_keyboard_present(prior_present);
        lv_group_set_default(prior_default);
        lv_group_delete(group);
    }

    static void release_keyboard() {
        KeyboardManager::instance().reset();
        helix::ui::UpdateQueue::instance().drain();
    }
};

/// Focus a registered textarea the way a tap does, through the input group.
lv_obj_t* focus_new_textarea(lv_obj_t* parent, lv_group_t* group) {
    lv_obj_t* ta = lv_textarea_create(parent);
    lv_textarea_set_one_line(ta, true);
    KeyboardManager::instance().register_textarea(ta);
    lv_group_focus_obj(ta);
    REQUIRE(lv_group_get_focused(group) == ta);
    return ta;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "The on-screen keyboard is suppressed only with the setting on and a keyboard "
                 "attached",
                 "[1572][keyboard]") {
    ScopedKeyboardPolicy policy(test_screen());
    auto& settings = DisplaySettingsManager::instance();

    struct Row {
        bool hide_setting;
        bool present;
        bool keyboard_shown;
    };
    const Row rows[] = {
        {false, false, true},
        {false, true, true},
        {true, false, true},
        {true, true, false},
    };
    for (const Row& row : rows) {
        INFO("hide setting " << row.hide_setting << ", keyboard attached " << row.present);
        settings.set_hide_keyboard_with_hardware(row.hide_setting);
        settings.set_hardware_keyboard_present(row.present);
        CHECK(settings.soft_keyboard_suppressed() == (row.hide_setting && row.present));

        // A screen child placed below the top, which an unsuppressed hide() slides back to y=0.
        lv_obj_t* placed = lv_obj_create(lv_screen_active());
        lv_obj_set_y(placed, 37);
        lv_obj_t* ta = focus_new_textarea(test_screen(), policy.group);
        CHECK(KeyboardManager::instance().is_visible() == row.keyboard_shown);
        CHECK(lv_obj_has_state(ta, LV_STATE_FOCUSED));
        // What a keypad indev in this group delivers for each key.
        lv_group_send_data(policy.group, 'o');
        lv_group_send_data(policy.group, 'k');
        CHECK(std::string(lv_textarea_get_text(ta)) == "ok");

        lv_obj_delete(ta);
        KeyboardManager::instance().hide();
        process_lvgl(400);
        REQUIRE_FALSE(KeyboardManager::instance().is_visible());
        lv_obj_update_layout(placed);
        if (!row.keyboard_shown)
            CHECK(lv_obj_get_y(placed) == 37);
        lv_obj_delete(placed);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Suppression turning on takes down a keyboard already raised for another field",
                 "[1572][keyboard]") {
    ScopedKeyboardPolicy policy(test_screen());
    auto& settings = DisplaySettingsManager::instance();
    settings.set_hide_keyboard_with_hardware(false);
    settings.set_hardware_keyboard_present(true);

    lv_obj_t* first = focus_new_textarea(test_screen(), policy.group);
    REQUIRE(KeyboardManager::instance().is_visible());
    lv_obj_t* kb = KeyboardManager::instance().get_instance();
    REQUIRE(lv_keyboard_get_textarea(kb) == first);

    // A direct show() for another field, as a caller that raises the keyboard
    // itself does, with no defocus of the first field in between.
    settings.set_hide_keyboard_with_hardware(true);
    lv_obj_t* second = lv_textarea_create(test_screen());
    KeyboardManager::instance().show(second);
    process_lvgl(400);

    CHECK_FALSE(KeyboardManager::instance().is_visible());
    CHECK(lv_keyboard_get_textarea(kb) == nullptr);

    lv_obj_delete(second);
    lv_obj_delete(first);
}
