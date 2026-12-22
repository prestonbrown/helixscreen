// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Arrow, OK and Back navigation (#1871): keys go through a real keypad input device
// into KeyNavigator, and the tests read where LVGL's focus lands.

#include "ui_fonts.h"
#include "ui_key_nav.h"
#include "ui_keyboard_manager.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../ui_test_utils.h"
#include "config.h"
#include "core/update_queue.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "scope_exit.h"
#include "theme_manager.h"

#include <algorithm>
#include <deque>
#include <utility>

#include "../catch_amalgamated.hpp"

#if LV_USE_SDL
#include "lvgl/src/drivers/sdl/lv_sdl_private.h"

#include <SDL.h>
#endif

using helix::ui::KeyNavigator;

namespace {

/// A keypad whose key presses the test queues, read the way LVGL reads a real one.
class Keypad {
  public:
    Keypad() : indev_(lv_indev_create()), group_(lv_group_create()) {
        lv_indev_set_type(indev_, LV_INDEV_TYPE_KEYPAD);
        lv_indev_set_mode(indev_, LV_INDEV_MODE_EVENT);
        lv_indev_set_user_data(indev_, this);
        lv_indev_set_read_cb(indev_, [](lv_indev_t* indev, lv_indev_data_t* data) {
            auto* self = static_cast<Keypad*>(lv_indev_get_user_data(indev));
            if (self->queue_.empty()) {
                data->key = self->last_key_;
                data->state = self->holding_ ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
                return;
            }
            auto [key, pressed] = self->queue_.front();
            self->queue_.pop_front();
            self->last_key_ = key;
            data->key = key;
            data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        });
        previous_default_ = lv_group_get_default();
        lv_group_set_default(group_);
        lv_indev_set_group(indev_, group_);
        KeyNavigator::instance().attach(indev_);
    }
    ~Keypad() {
        KeyNavigator::instance().reset();
        lv_indev_delete(indev_);
        lv_group_set_default(previous_default_);
        lv_group_delete(group_);
    }

    /// One full press and release of @p key.
    void press(uint32_t key) {
        queue_.emplace_back(key, true);
        queue_.emplace_back(key, false);
        // An event-mode device reads one sample a call, as SDL's keyboard does.
        while (!queue_.empty()) {
            lv_indev_read(indev_);
        }
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Holds @p key down for @p ms, the device reporting it held every 10 ms, then lets go.
    void hold(uint32_t key, uint32_t ms) {
        queue_.emplace_back(key, true);
        lv_indev_read(indev_);
        holding_ = true;
        for (uint32_t t = 0; t < ms; t += 10) {
            lv_tick_inc(10);
            lv_indev_read(indev_);
        }
        holding_ = false;
        lv_indev_read(indev_);
        helix::ui::UpdateQueue::instance().drain();
    }

    lv_obj_t* focused() const {
        return lv_group_get_focused(group_);
    }
    lv_group_t* group() const {
        return group_;
    }

  private:
    lv_indev_t* indev_;
    lv_group_t* group_;
    lv_group_t* previous_default_ = nullptr;
    std::deque<std::pair<uint32_t, bool>> queue_;
    uint32_t last_key_ = 0;
    bool holding_ = false;
};

lv_obj_t* make_button(lv_obj_t* parent, int32_t x, int32_t y, int32_t w = 80, int32_t h = 50) {
    lv_obj_t* b = lv_button_create(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    return b;
}

void count_click(lv_event_t* e) {
    ++*static_cast<int*>(lv_event_get_user_data(e));
}

/// A screen with a navbar column on the left and a 3x3 grid of buttons beside it.
class KeyNavFx : public LVGLTestFixture {
  public:
    KeyNavFx() {
        root = lv_obj_create(test_screen());
        lv_obj_set_size(root, 800, 480);
        lv_obj_set_style_pad_all(root, 0, 0);
        lv_obj_set_scrollable(root, false);
        for (int i = 0; i < 3; ++i) {
            navbar[i] = make_button(root, 0, 40 + i * 140, 60, 60);
        }
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                grid[r][c] = make_button(root, 200 + c * 180, 40 + r * 140);
            }
        }
        lv_obj_update_layout(root);
        // Nothing focused yet, as on a screen the keys have not touched.
        lv_group_remove_all_objs(keys.group());
        KeyNavigator::instance().set_scope_provider([this] { return scope; });
        KeyNavigator::instance().set_wake_hook([] { return false; });
        scope = root;
    }

    Keypad keys;
    lv_obj_t* root = nullptr;
    lv_obj_t* scope = nullptr;
    lv_obj_t* navbar[3] = {};
    lv_obj_t* grid[3][3] = {};
};

} // namespace

TEST_CASE_METHOD(KeyNavFx, "arrows move focus to the nearest control in their direction",
                 "[key_nav]") {
    keys.press(LV_KEY_RIGHT); // nothing focused: the scope's first control takes focus
    REQUIRE(keys.focused() == navbar[0]);

    keys.press(LV_KEY_RIGHT);
    CHECK(keys.focused() == grid[0][0]);
    keys.press(LV_KEY_RIGHT);
    CHECK(keys.focused() == grid[0][1]);
    keys.press(LV_KEY_DOWN);
    CHECK(keys.focused() == grid[1][1]);
    keys.press(LV_KEY_DOWN);
    CHECK(keys.focused() == grid[2][1]);
    keys.press(LV_KEY_DOWN); // the bottom edge holds
    CHECK(keys.focused() == grid[2][1]);
    keys.press(LV_KEY_LEFT);
    CHECK(keys.focused() == grid[2][0]);
    // Off the content's left edge onto the navbar button in the same row.
    keys.press(LV_KEY_LEFT);
    CHECK(keys.focused() == navbar[2]);
    keys.press(LV_KEY_UP);
    CHECK(keys.focused() == navbar[1]);
}

TEST_CASE_METHOD(KeyNavFx, "hidden, disabled, inert and press-only objects are never focused",
                 "[key_nav]") {
    lv_obj_set_hidden(grid[0][1], true);
    lv_obj_add_state(grid[0][2], LV_STATE_DISABLED);
    // A plain container reacts to no tap; a card with a click handler does.
    lv_obj_t* inert = lv_obj_create(root);
    lv_obj_set_pos(inert, 400, 0);
    lv_obj_set_size(inert, 60, 30);
    // A press handler alone marks a gesture surface (a swipe carousel), not an action.
    lv_obj_t* surface = lv_obj_create(root);
    lv_obj_set_pos(surface, 470, 40);
    lv_obj_set_size(surface, 60, 50);
    lv_obj_add_event_cb(surface, [](lv_event_t*) {}, LV_EVENT_PRESSED, nullptr);
    int clicks = 0;
    lv_obj_t* card = lv_obj_create(root);
    lv_obj_set_pos(card, 740, 40);
    lv_obj_set_size(card, 50, 50);
    lv_obj_add_event_cb(card, count_click, LV_EVENT_CLICKED, &clicks);
    lv_obj_update_layout(root);

    lv_group_add_obj(keys.group(), grid[0][0]);
    lv_group_focus_obj(grid[0][0]);
    keys.press(LV_KEY_RIGHT);
    CHECK(keys.focused() == card);
    keys.press(LV_KEY_ENTER);
    CHECK(clicks == 1);
}

TEST_CASE_METHOD(KeyNavFx, "a container that hit-tests its controls yields to them", "[key_nav]") {
    // A home carousel clicks whatever tile lies under the finger; the tiles are the targets.
    int clicks = 0;
    lv_obj_t* host = lv_obj_create(root);
    lv_obj_set_pos(host, 200, 400);
    lv_obj_set_size(host, 500, 70);
    lv_obj_add_event_cb(host, count_click, LV_EVENT_CLICKED, &clicks);
    lv_obj_t* tile = lv_obj_create(host);
    lv_obj_set_size(tile, 100, 40);
    lv_obj_add_event_cb(tile, count_click, LV_EVENT_CLICKED, &clicks);
    // A count badge over a bell repeats the bell's action; the bell is the one target.
    lv_obj_t* bell = lv_obj_create(host);
    lv_obj_set_pos(bell, 300, 0);
    lv_obj_set_size(bell, 40, 40);
    lv_obj_add_event_cb(bell, count_click, LV_EVENT_CLICKED, &clicks);
    lv_obj_t* badge = lv_obj_create(host);
    lv_obj_set_pos(badge, 320, 0);
    lv_obj_set_size(badge, 20, 20);
    lv_obj_add_event_cb(badge, count_click, LV_EVENT_CLICKED, &clicks);
    lv_obj_update_layout(root);

    const std::vector<lv_obj_t*> list = KeyNavigator::candidates(root);
    auto has = [&list](lv_obj_t* o) {
        return std::find(list.begin(), list.end(), o) != list.end();
    };
    CHECK(has(tile));
    CHECK(has(bell));
    CHECK_FALSE(has(host));
    CHECK_FALSE(has(badge));
}

TEST_CASE_METHOD(LVGLTestFixture, "Up from a settings row reaches the switch of the row above",
                 "[key_nav]") {
    // The switch sits at the far end of its row; the overlay's header spans the full width
    // farther up. The nearer switch wins even though the header is better centered.
    auto box = [this](int32_t x, int32_t y, int32_t w, int32_t h) {
        lv_obj_t* o = lv_obj_create(test_screen());
        lv_obj_set_pos(o, x, y);
        lv_obj_set_size(o, w, h);
        return o;
    };
    lv_obj_t* header = box(76, 0, 697, 60);
    lv_obj_t* toggle = box(704, 94, 64, 32);
    lv_obj_t* row = box(84, 152, 708, 85);
    lv_obj_update_layout(test_screen());
    CHECK(KeyNavigator::pick(row, {header, toggle}, LV_KEY_UP) == toggle);
}

TEST_CASE_METHOD(LVGLTestFixture, "an arrow takes a control on screen before one scrolled away",
                 "[key_nav]") {
    // A carousel 400 wide: the next page's tile sits straight ahead past the viewport's edge,
    // a tile on this page sits lower down.
    lv_obj_t* viewport = lv_obj_create(test_screen());
    lv_obj_set_pos(viewport, 100, 0);
    lv_obj_set_size(viewport, 400, 300);
    lv_obj_set_style_pad_all(viewport, 0, 0);
    auto box = [](lv_obj_t* parent, int32_t x, int32_t y) {
        lv_obj_t* o = lv_obj_create(parent);
        lv_obj_set_pos(o, x, y);
        lv_obj_set_size(o, 100, 60);
        return o;
    };
    lv_obj_t* from = box(test_screen(), 0, 0);
    lv_obj_t* lower = box(viewport, 20, 200);
    lv_obj_t* next_page = box(viewport, 420, 0);
    lv_obj_update_layout(test_screen());
    CHECK(KeyNavigator::pick(from, {next_page, lower}, LV_KEY_RIGHT) == lower);
    // From the page's last tile, Right still reaches the next page.
    CHECK(KeyNavigator::pick(lower, {next_page, lower}, LV_KEY_RIGHT) == next_page);
}

TEST_CASE_METHOD(KeyNavFx, "a control added since the last frame is reachable at once",
                 "[key_nav]") {
    // A panel rebuilt by a theme change has no positions until its next layout pass.
    keys.press(LV_KEY_RIGHT);
    for (int i = 0; i < 3; ++i) {
        keys.press(LV_KEY_RIGHT);
    }
    REQUIRE(keys.focused() == grid[0][2]);
    lv_obj_t* added = make_button(root, 700, 40);
    keys.press(LV_KEY_RIGHT);
    CHECK(keys.focused() == added);
}

TEST_CASE_METHOD(KeyNavFx, "OK on a control under the top layer lands focus in the layer instead",
                 "[key_nav]") {
    int clicks = 0;
    lv_obj_add_event_cb(grid[1][1], count_click, LV_EVENT_CLICKED, &clicks);
    lv_group_add_obj(keys.group(), grid[1][1]);
    lv_group_focus_obj(grid[1][1]);

    lv_obj_t* overlay = lv_obj_create(test_screen());
    lv_obj_set_size(overlay, 400, 300);
    lv_obj_t* inside = make_button(overlay, 20, 20);
    int inside_clicks = 0;
    lv_obj_add_event_cb(inside, count_click, LV_EVENT_CLICKED, &inside_clicks);
    lv_obj_update_layout(overlay);
    scope = overlay;
    REQUIRE(keys.focused() == grid[1][1]);

    keys.press(LV_KEY_ENTER);
    CHECK(clicks == 0);
    CHECK(inside_clicks == 0); // the press only placed the focus
    CHECK(keys.focused() == inside);
    keys.press(LV_KEY_LEFT); // nothing else in the layer: focus stays inside it
    CHECK(keys.focused() == inside);
}

TEST_CASE_METHOD(KeyNavFx, "closing a layer hands focus back to the control that opened it",
                 "[key_nav]") {
    keys.press(LV_KEY_DOWN);
    keys.press(LV_KEY_RIGHT);
    keys.press(LV_KEY_DOWN);
    keys.press(LV_KEY_RIGHT);
    // grid[1][1] joined the group after the opener, so LVGL's own refocus lands there.
    keys.press(LV_KEY_LEFT);
    lv_obj_t* opener = keys.focused();
    REQUIRE(opener == grid[1][0]);

    lv_obj_t* overlay = lv_obj_create(test_screen());
    lv_obj_set_size(overlay, 400, 300);
    lv_obj_t* inside = make_button(overlay, 20, 20);
    lv_obj_update_layout(overlay);
    scope = overlay;
    KeyNavigator::instance().scope_changed();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(keys.focused() == inside);

    lv_obj_delete(overlay);
    scope = root;
    KeyNavigator::instance().scope_changed();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(keys.focused() == opener);
    CHECK(lv_obj_has_state(opener, LV_STATE_FOCUS_KEY));
}

namespace {

/// A dialog-sized layer whose controls make each entry edge give a different answer: two
/// controls on each side of a diamond, so every rule's tie-break is in play too.
class EntryFx : public KeyNavFx {
  public:
    EntryFx() {
        layer = lv_obj_create(test_screen());
        lv_obj_set_size(layer, 800, 480);
        lv_obj_set_style_pad_all(layer, 0, 0);
        lv_obj_set_scrollable(layer, false);
        north_left = make_button(layer, 300, 30);
        north_right = make_button(layer, 420, 30);
        west_top = make_button(layer, 100, 150);
        west_bottom = make_button(layer, 100, 280);
        east_top = make_button(layer, 600, 150);
        east_bottom = make_button(layer, 600, 280);
        south_left = make_button(layer, 300, 400);
        south_right = make_button(layer, 420, 400);
        lv_obj_update_layout(layer);
        lv_group_remove_all_objs(keys.group()); // a new button joins the default group
        scope = layer;
    }

    lv_obj_t* layer = nullptr;
    lv_obj_t* north_left = nullptr;
    lv_obj_t* north_right = nullptr;
    lv_obj_t* west_top = nullptr;
    lv_obj_t* west_bottom = nullptr;
    lv_obj_t* east_top = nullptr;
    lv_obj_t* east_bottom = nullptr;
    lv_obj_t* south_left = nullptr;
    lv_obj_t* south_right = nullptr;
};

} // namespace

TEST_CASE_METHOD(EntryFx, "the first arrow into a layer enters from the edge it moves away from",
                 "[key_nav]") {
    SECTION("Right lands nearest the left edge, the upper of two") {
        keys.press(LV_KEY_RIGHT);
        CHECK(keys.focused() == west_top);
    }
    SECTION("Left lands nearest the right edge, the upper of two") {
        keys.press(LV_KEY_LEFT);
        CHECK(keys.focused() == east_top);
    }
    SECTION("Down lands nearest the top edge, the left of two") {
        keys.press(LV_KEY_DOWN);
        CHECK(keys.focused() == north_left);
    }
    SECTION("Up lands nearest the bottom edge, the left of two") {
        keys.press(LV_KEY_UP);
        CHECK(keys.focused() == south_left);
    }
}

TEST_CASE_METHOD(EntryFx,
                 "OK as the first key into a layer lands on its first control in reading order",
                 "[key_nav]") {
    int clicks = 0;
    lv_obj_add_event_cb(north_left, count_click, LV_EVENT_CLICKED, &clicks);
    keys.press(LV_KEY_ENTER); // the top row first, then its left end
    CHECK(keys.focused() == north_left);
    CHECK(clicks == 0); // the press only placed the focus
}

namespace {

/// A dialog in XML whose start is declared: a close button at the top right reads first
/// and is where Left and Down would enter; the declared start sits in the middle.
constexpr const char* kStartDialogXml = R"(
<component>
  <view extends="lv_obj" width="800" height="480" style_pad_all="0" scrollable="false">
    <lv_button name="close" x="700" y="0" width="80" height="50"/>
    <lv_button name="west" x="0" y="200" width="80" height="50"/>
    <lv_button name="south" x="300" y="400" width="80" height="50"/>
    <lv_button name="start" x="400" y="200" width="80" height="50" key_nav_start="true"/>
  </view>
</component>)";

/// The same dialog with the mark on a keypad container: its first control is the start.
constexpr const char* kStartPadXml = R"(
<component>
  <view extends="lv_obj" width="800" height="480" style_pad_all="0" scrollable="false">
    <lv_button name="close" x="700" y="0" width="80" height="50"/>
    <lv_button name="west" x="0" y="200" width="80" height="50"/>
    <lv_obj name="pad" x="300" y="150" width="300" height="200" style_pad_all="0"
            scrollable="false" key_nav_start="true">
      <lv_button name="digit_2" x="100" y="0" width="80" height="50"/>
      <lv_button name="digit_1" x="0" y="0" width="80" height="50"/>
      <lv_button name="digit_4" x="0" y="100" width="80" height="50"/>
    </lv_obj>
  </view>
</component>)";

/// Creates the layer with nothing focused, as a dialog the keys have not reached yet.
lv_obj_t* create_xml_layer(lv_obj_t* parent, lv_group_t* group, const char* name, const char* xml) {
    lv_xml_component_unregister(name);
    REQUIRE(lv_xml_register_component_from_data(name, xml) == LV_RESULT_OK);
    auto* layer = static_cast<lv_obj_t*>(lv_xml_create(parent, name, nullptr));
    REQUIRE(layer != nullptr);
    lv_obj_update_layout(layer);
    lv_group_remove_all_objs(group); // a new button joins the default group
    return layer;
}

} // namespace

TEST_CASE_METHOD(KeyNavFx, "a control marked key_nav_start is where any entry into its layer lands",
                 "[key_nav]") {
    scope = create_xml_layer(test_screen(), keys.group(), "key_nav_start_dialog", kStartDialogXml);
    lv_obj_t* start = lv_obj_find_by_name(scope, "start");
    REQUIRE(start != nullptr);

    SECTION("Right") {
        keys.press(LV_KEY_RIGHT);
    }
    SECTION("Left") {
        keys.press(LV_KEY_LEFT);
    }
    SECTION("Down") {
        keys.press(LV_KEY_DOWN);
    }
    SECTION("Up") {
        keys.press(LV_KEY_UP);
    }
    SECTION("OK") {
        keys.press(LV_KEY_ENTER);
    }
    SECTION("the layer opening after a key") {
        lv_obj_t* layer = scope;
        scope = root;
        keys.press(LV_KEY_RIGHT); // a key in the layer below is the last input
        scope = layer;
        KeyNavigator::instance().scope_changed();
        helix::ui::UpdateQueue::instance().drain();
    }
    CHECK(keys.focused() == start);
}

TEST_CASE_METHOD(KeyNavFx, "a container marked key_nav_start starts at its first control",
                 "[key_nav]") {
    scope = create_xml_layer(test_screen(), keys.group(), "key_nav_start_pad", kStartPadXml);
    lv_obj_t* digit_1 = lv_obj_find_by_name(scope, "digit_1");
    REQUIRE(digit_1 != nullptr);
    keys.press(LV_KEY_LEFT);
    CHECK(keys.focused() == digit_1);
}

TEST_CASE_METHOD(KeyNavFx, "a layer's remembered control wins over its declared start",
                 "[key_nav]") {
    scope = create_xml_layer(test_screen(), keys.group(), "key_nav_start_dialog", kStartDialogXml);
    lv_obj_t* start = lv_obj_find_by_name(scope, "start");
    lv_obj_t* south = lv_obj_find_by_name(scope, "south");
    keys.press(LV_KEY_RIGHT);
    REQUIRE(keys.focused() == start);
    keys.press(LV_KEY_DOWN);
    REQUIRE(keys.focused() == south);

    // Focus leaves the layer (a layer over it came and went); the next key returns to it.
    lv_group_remove_all_objs(keys.group());
    keys.press(LV_KEY_RIGHT);
    CHECK(keys.focused() == south);
}

TEST_CASE_METHOD(KeyNavFx, "a slider changes value only in edit mode", "[key_nav]") {
    lv_obj_t* slider = lv_slider_create(root);
    lv_obj_set_pos(slider, 200, 420);
    lv_obj_set_size(slider, 300, 20);
    lv_slider_set_range(slider, 0, 100);
    lv_slider_set_value(slider, 50, LV_ANIM_OFF);
    // Settings that commit on release (machine limits) must hear the edit end.
    int releases = 0;
    lv_obj_add_event_cb(slider, count_click, LV_EVENT_RELEASED, &releases);
    lv_obj_update_layout(root);
    lv_group_focus_obj(slider);

    keys.press(LV_KEY_RIGHT); // not editing: Right moves focus
    CHECK(lv_slider_get_value(slider) == 50);
    REQUIRE(keys.focused() != slider);

    lv_group_focus_obj(slider);
    keys.press(LV_KEY_ENTER);
    REQUIRE(lv_group_get_editing(keys.group()));
    keys.press(LV_KEY_RIGHT);
    CHECK(lv_slider_get_value(slider) == 55);
    keys.press(LV_KEY_LEFT);
    keys.press(LV_KEY_LEFT);
    CHECK(lv_slider_get_value(slider) == 45);
    CHECK(keys.focused() == slider);
    CHECK(releases == 0);

    keys.press(LV_KEY_ESC); // Back leaves edit mode, and only that
    CHECK_FALSE(lv_group_get_editing(keys.group()));
    CHECK(keys.focused() == slider);
    CHECK(releases == 1);
    keys.press(LV_KEY_ENTER); // OK ends an edit too; one that moved nothing owes no release
    keys.press(LV_KEY_ENTER);
    CHECK(releases == 1);
    keys.press(LV_KEY_ENTER);
    keys.press(LV_KEY_LEFT);
    keys.press(LV_KEY_ENTER);
    CHECK(releases == 2);
    CHECK(lv_slider_get_value(slider) == 40);
    lv_slider_set_value(slider, 45, LV_ANIM_OFF);
    keys.press(LV_KEY_UP);
    CHECK(lv_slider_get_value(slider) == 45);
    CHECK(keys.focused() != slider);
}

TEST_CASE_METHOD(KeyNavFx, "a held arrow repeats; a held OK does not", "[key_nav]") {
    // LVGL's keypad defaults: the first repeat at 400 ms, then one every 100 ms.
    keys.press(LV_KEY_RIGHT);
    REQUIRE(keys.focused() == navbar[0]);
    keys.hold(LV_KEY_RIGHT, 350); // a press shorter than the repeat delay steps once
    CHECK(keys.focused() == grid[0][0]);
    keys.hold(LV_KEY_DOWN, 520); // the press, then repeats at 400 and 500 ms
    CHECK(keys.focused() == grid[2][0]);

    lv_obj_t* slider = lv_slider_create(root);
    lv_obj_set_pos(slider, 200, 420);
    lv_obj_set_size(slider, 300, 20);
    lv_slider_set_range(slider, 0, 100);
    lv_slider_set_value(slider, 50, LV_ANIM_OFF);
    lv_obj_update_layout(root);
    lv_group_focus_obj(slider);
    keys.hold(LV_KEY_ENTER, 450); // OK enters edit mode once, never toggles back out
    REQUIRE(lv_group_get_editing(keys.group()));
    keys.hold(LV_KEY_RIGHT, 520); // in edit mode a held arrow keeps stepping
    CHECK(lv_slider_get_value(slider) == 65);
}

TEST_CASE_METHOD(KeyNavFx, "a touch hides the focus ring and leaves edit mode", "[key_nav]") {
    lv_obj_t* slider = lv_slider_create(root);
    lv_obj_set_pos(slider, 200, 420);
    lv_obj_set_size(slider, 300, 20);
    int releases = 0;
    lv_obj_add_event_cb(slider, count_click, LV_EVENT_RELEASED, &releases);
    lv_obj_update_layout(root);
    lv_group_focus_obj(slider);
    keys.press(LV_KEY_ENTER);
    keys.press(LV_KEY_RIGHT);
    REQUIRE(lv_group_get_editing(keys.group()));
    REQUIRE(lv_obj_has_state(slider, LV_STATE_FOCUS_KEY));

    UITest::init(test_screen());
    lv_indev_t* pointer = UITest::pointer_indev();
    REQUIRE(pointer != nullptr);
    KeyNavigator::instance().watch_pointer(pointer);
    REQUIRE(UITest::click_at(700, 470));

    CHECK_FALSE(lv_group_get_editing(keys.group()));
    CHECK_FALSE(lv_obj_has_state(slider, LV_STATE_FOCUS_KEY));
    CHECK_FALSE(KeyNavigator::instance().key_input_last());
    CHECK(releases == 1); // the key edit's release, before the tap elsewhere
    UITest::cleanup();
}

TEST_CASE_METHOD(KeyNavFx, "a key press on a sleeping screen wakes it and does nothing else",
                 "[key_nav][sleep]") {
    helix::Config* config = helix::Config::get_instance();
    config->set<int>("/display/screensaver_type", 0);
    config->set<int>("/display/dim_sec", 600);
    config->set<int>("/display/sleep_sec", 60);
    DisplaySettingsManager::instance().deinit_subjects();
    DisplaySettingsManager::instance().init_subjects();
    {
        DisplayManager dm; // no init(): software-overlay sleep on the test display
        dm.set_dim_timeout(600);
        KeyNavigator::instance().set_wake_hook([&dm] { return dm.note_wake_key("keypad"); });
        int clicks = 0;
        lv_obj_add_event_cb(grid[0][0], count_click, LV_EVENT_CLICKED, &clicks);
        lv_group_add_obj(keys.group(), grid[0][0]);
        lv_group_focus_obj(grid[0][0]);

        lv_display_trigger_activity(nullptr);
        lv_tick_inc(61000);
        dm.check_display_sleep();
        REQUIRE(dm.is_display_sleeping());

        keys.press(LV_KEY_ENTER);
        dm.check_display_sleep();
        CHECK_FALSE(dm.is_display_sleeping());
        CHECK(clicks == 0);
        keys.press(LV_KEY_RIGHT);
        CHECK(keys.focused() == grid[0][1]); // awake: the next press acts

        lv_group_focus_obj(grid[0][0]);
        keys.press(LV_KEY_ENTER);
        CHECK(clicks == 1);
        KeyNavigator::instance().set_wake_hook([] { return false; });
    }
    DisplaySettingsManager::instance().deinit_subjects();
    DisplaySettingsManager::instance().init_subjects();
}

namespace {

/// The default scope rule against a real dialog.
class KeyNavModalFx : public LVGLUITestFixture {
  public:
    KeyNavModalFx() {
        DisplaySettingsManager::instance().set_animations_enabled(false);
        UITest::init(test_screen());
        KeyNavigator::instance().set_wake_hook([] { return false; });
        opener = make_button(test_screen(), 20, 20);
        lv_obj_update_layout(test_screen());
        lv_group_remove_all_objs(keys.group());
    }
    ~KeyNavModalFx() override {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(100);
        UITest::cleanup();
        DisplaySettingsManager::instance().set_animations_enabled(true);
    }

    Keypad keys;
    lv_obj_t* opener = nullptr;
};

bool in_dialog_tree(lv_obj_t* obj, const lv_obj_t* root) {
    for (; obj != nullptr; obj = lv_obj_get_parent(obj)) {
        if (obj == root) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE_METHOD(KeyNavModalFx, "a dialog keeps focus inside it and Back closes it", "[key_nav]") {
    keys.press(LV_KEY_DOWN);
    REQUIRE(keys.focused() == opener);

    lv_obj_t* dialog = helix::ui::modal_alert("Title", "Message");
    REQUIRE(dialog != nullptr);
    process_lvgl(50);
    REQUIRE(ModalStack::instance().top_dialog() == dialog);

    for (uint32_t key : {LV_KEY_DOWN, LV_KEY_UP, LV_KEY_LEFT, LV_KEY_RIGHT, LV_KEY_ENTER}) {
        if (key == LV_KEY_ENTER) {
            break; // OK would press the dialog's button; the arrows are the trap under test
        }
        keys.press(key);
        INFO("key " << key);
        CHECK(in_dialog_tree(keys.focused(), dialog));
    }

    keys.press(LV_KEY_ESC);
    process_lvgl(400);
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(keys.focused() == opener);
}

TEST_CASE_METHOD(KeyNavModalFx, "the focus ring shows over a child that fills its control",
                 "[key_nav]") {
    // A chart card: the chart covers every pixel of the card it sits in.
    int clicks = 0;
    lv_obj_t* card = lv_obj_create(test_screen());
    lv_obj_set_pos(card, 20, 120);
    lv_obj_set_size(card, 200, 100);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_add_event_cb(card, count_click, LV_EVENT_CLICKED, &clicks);
    lv_obj_t* chart = lv_obj_create(card);
    lv_obj_set_size(chart, 200, 100);
    lv_obj_set_style_radius(chart, 0, 0);
    lv_obj_set_style_bg_color(chart, lv_color_hex(0xFF0000), 0);
    lv_obj_set_style_bg_opa(chart, LV_OPA_COVER, 0);
    lv_obj_set_clickable(chart, false);
    lv_obj_update_layout(test_screen());
    keys.press(LV_KEY_DOWN);
    keys.press(LV_KEY_DOWN);
    REQUIRE(keys.focused() == card);

    lv_draw_buf_t* snap = lv_snapshot_take(card, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(snap != nullptr);
    const uint32_t stride = snap->header.stride ? snap->header.stride : snap->header.w * 4;
    const uint8_t* px = snap->data + (snap->header.h / 2) * stride + 1 * 4; // left edge, middle
    const lv_color_t edge = lv_color_make(px[2], px[1], px[0]);
    lv_draw_buf_destroy(snap);
    CHECK(lv_color_eq(edge, ThemeManager::instance().current_palette().text));
}

TEST_CASE_METHOD(KeyNavModalFx, "the focus ring takes the theme's text color in light and dark",
                 "[key_nav]") {
    lv_obj_t* slider = lv_slider_create(test_screen());
    lv_obj_set_pos(slider, 200, 300);
    lv_obj_set_size(slider, 300, 20);
    // LVGL's base theme outlines an edited track in the accent at half opacity.
    static lv_style_t base_edit;
    lv_style_init(&base_edit);
    lv_style_set_outline_width(&base_edit, 3);
    lv_style_set_outline_opa(&base_edit, LV_OPA_50);
    lv_obj_add_style(slider, &base_edit, LV_PART_MAIN | LV_STATE_EDITED);
    lv_obj_update_layout(test_screen());
    lv_group_remove_all_objs(keys.group());
    keys.press(LV_KEY_DOWN);
    REQUIRE(keys.focused() == opener);
    REQUIRE(lv_obj_has_state(opener, LV_STATE_FOCUS_KEY));
    const int32_t ring_width = lv_obj_get_style_outline_width(opener, LV_PART_MAIN);
    CHECK(ring_width > 0);

    const bool dark = theme_manager_is_dark_mode();
    lv_color_t ring[2];
    for (int pass = 0; pass < 2; ++pass) {
        INFO("dark mode " << theme_manager_is_dark_mode());
        ring[pass] = lv_obj_get_style_outline_color(opener, LV_PART_MAIN);
        CHECK(lv_color_eq(ring[pass], ThemeManager::instance().current_palette().text));
        theme_manager_toggle_dark_mode();
    }
    REQUIRE(theme_manager_is_dark_mode() == dark);
    CHECK_FALSE(lv_color_eq(ring[0], ring[1])); // the ring follows the mode

    // Edit mode wears the accent instead.
    keys.press(LV_KEY_DOWN);
    REQUIRE(keys.focused() == slider);
    keys.press(LV_KEY_ENTER);
    // A slider wears its ring on the knob, in the accent while editing.
    REQUIRE(lv_obj_has_state(slider, LV_STATE_EDITED));
    CHECK(lv_color_eq(lv_obj_get_style_border_color(slider, LV_PART_KNOB),
                      ThemeManager::instance().current_palette().primary));
    CHECK(lv_obj_get_style_border_width(slider, LV_PART_KNOB) > 0);
    // The base theme's faint edit outline on the track gives way to the knob.
    CHECK(lv_obj_get_style_outline_width(slider, LV_PART_MAIN) == 0);

    // A tap focuses without the ring: touch users never see it.
    lv_obj_t* touched = make_button(test_screen(), 600, 20);
    lv_obj_update_layout(test_screen());
    REQUIRE(UITest::click_at(640, 45));
    REQUIRE(keys.focused() == touched);
    CHECK_FALSE(lv_obj_has_state(touched, LV_STATE_FOCUS_KEY));
    CHECK(lv_obj_get_style_outline_width(touched, LV_PART_MAIN) < ring_width);
}

// The setup wizard is built beside the app layout, not pushed as an overlay; arrows must
// land on its controls, never on the home screen it covers.
namespace {

/// An app layout of the screen's size with one control, set as the navigator's layout
/// for the case and put back after it.
class CoverFx : public LVGLUITestFixture {
  public:
    CoverFx() : saved_(NavigationManagerTestAccess::app_layout_widget(nav())) {
        layout = lv_obj_create(test_screen());
        lv_obj_set_size(layout, 800, 480);
        home_button = make_button(layout, 20, 20);
        nav().set_app_layout(layout);
        lv_obj_update_layout(test_screen());
        lv_group_remove_all_objs(keys.group());
    }
    ~CoverFx() override {
        KeyNavigator::instance().set_root_back_handler(nullptr);
        helix::ui::UpdateQueue::instance().drain();
        NavigationManagerTestAccess::set_panel_stack(nav(), {});
        nav().set_app_layout(saved_);
    }
    static NavigationManager& nav() {
        return NavigationManager::instance();
    }
    /// A sibling of the layout stacked above it.
    lv_obj_t* sibling(int32_t w, int32_t h) {
        lv_obj_t* obj = lv_obj_create(test_screen());
        lv_obj_set_size(obj, w, h);
        return obj;
    }

    Keypad keys;
    lv_obj_t* layout = nullptr;
    lv_obj_t* home_button = nullptr;

  private:
    lv_obj_t* saved_;
};

} // namespace

TEST_CASE_METHOD(CoverFx, "a full-screen flow laid over the app layout takes the keys",
                 "[key_nav]") {
    lv_obj_t* hidden = sibling(800, 480);
    make_button(hidden, 600, 400);
    lv_obj_set_hidden(hidden, true);
    lv_obj_t* toast = sibling(200, 60);
    make_button(toast, 0, 0, 40, 40);
    lv_obj_update_layout(test_screen());

    keys.press(LV_KEY_RIGHT); // neither a hidden flow nor a toast is the scope
    CHECK(keys.focused() == home_button);

    lv_obj_t* wizard = sibling(800, 480);
    lv_obj_t* wizard_button = make_button(wizard, 600, 400);
    lv_obj_update_layout(test_screen());

    keys.press(LV_KEY_RIGHT);
    CHECK(keys.focused() == wizard_button);
}

TEST_CASE_METHOD(CoverFx, "Back under a full-screen flow goes to the flow, never the app",
                 "[key_nav]") {
    int root_backs = 0;
    KeyNavigator::instance().set_root_back_handler([&root_backs] { ++root_backs; });
    lv_obj_t* wizard = sibling(800, 480);
    lv_obj_t* busy_button = make_button(wizard, 600, 400);
    lv_obj_add_state(busy_button, LV_STATE_DISABLED); // a step busy connecting
    uint32_t wizard_key = 0;
    lv_obj_add_event_cb(
        wizard,
        [](lv_event_t* e) {
            *static_cast<uint32_t*>(lv_event_get_user_data(e)) = lv_event_get_key(e);
        },
        LV_EVENT_KEY, &wizard_key);
    lv_obj_update_layout(test_screen());

    keys.press(LV_KEY_RIGHT); // nothing to press in the flow, and nothing under it either
    CHECK(keys.focused() != home_button);
    keys.press(LV_KEY_ESC);
    CHECK(wizard_key == LV_KEY_ESC);
    CHECK(root_backs == 0);

    lv_obj_set_hidden(wizard, true);
    keys.press(LV_KEY_ESC); // with the flow gone, Back at home is the app's again
    CHECK(root_backs == 1);
}

TEST_CASE_METHOD(KeyNavFx, "Back on a dropdown closes its open list, and otherwise goes back",
                 "[key_nav]") {
    lv_obj_t* dropdown = lv_dropdown_create(root);
    lv_obj_set_pos(dropdown, 600, 420);
    lv_dropdown_set_options(dropdown, "one\ntwo");
    lv_group_add_obj(keys.group(), dropdown);
    lv_group_focus_obj(dropdown);
    int root_backs = 0;
    KeyNavigator::instance().set_root_back_handler([&root_backs] { ++root_backs; });
    helix::ScopeExit cleanup([] { KeyNavigator::instance().set_root_back_handler(nullptr); });
    lv_obj_update_layout(test_screen());

    lv_dropdown_open(dropdown);
    keys.press(LV_KEY_ESC);
    CHECK_FALSE(lv_dropdown_is_open(dropdown));
    CHECK(root_backs == 0);

    keys.press(LV_KEY_ESC); // closed: Back leaves, not swallowed by the focused dropdown
    CHECK(root_backs == 1);
}

TEST_CASE_METHOD(CoverFx, "a full-screen flow over an open overlay takes the keys", "[key_nav]") {
    lv_obj_t* overlay = sibling(600, 480);
    make_button(overlay, 20, 20);
    NavigationManagerTestAccess::set_panel_stack(nav(), {layout, overlay});
    REQUIRE(helix::nav::top_overlay() == overlay);

    lv_obj_t* wizard = sibling(800, 480);
    lv_obj_t* wizard_button = make_button(wizard, 600, 400);
    lv_obj_update_layout(test_screen());

    keys.press(LV_KEY_RIGHT);
    CHECK(keys.focused() == wizard_button);
}

TEST_CASE_METHOD(CoverFx, "a full-screen layer on the top layer takes the keys and Back",
                 "[key_nav]") {
    auto top_child = [](int32_t w, int32_t h) {
        lv_obj_t* obj = lv_obj_create(lv_layer_top());
        lv_obj_set_size(obj, w, h);
        return obj;
    };
    lv_obj_t* confetti = top_child(800, 480); // full-screen, nothing to press
    lv_obj_t* tour = top_child(800, 480);
    helix::ScopeExit cleanup([&] {
        lv_obj_delete(tour);
        lv_obj_delete(confetti);
    });
    lv_obj_t* tour_button = make_button(tour, 600, 400);
    lv_obj_set_hidden(tour, true);
    lv_obj_update_layout(lv_layer_top());

    keys.press(LV_KEY_RIGHT); // a top layer with no control leaves the keys with the app
    CHECK(keys.focused() == home_button);

    lv_obj_set_hidden(tour, false);
    uint32_t tour_key = 0;
    lv_obj_add_event_cb(
        tour,
        [](lv_event_t* e) {
            *static_cast<uint32_t*>(lv_event_get_user_data(e)) = lv_event_get_key(e);
        },
        LV_EVENT_KEY, &tour_key);
    lv_obj_update_layout(lv_layer_top());

    keys.press(LV_KEY_RIGHT);
    CHECK(keys.focused() == tour_button);
    keys.press(LV_KEY_ESC);
    CHECK(tour_key == LV_KEY_ESC);
}

namespace {

/// A full-screen layer with one button on LVGL's top layer, deleted with the case.
struct TopLayer {
    lv_obj_t* root = lv_obj_create(lv_layer_top());
    lv_obj_t* button = nullptr;
    uint32_t last_key = 0;
    TopLayer() {
        lv_obj_set_size(root, 800, 480);
        button = make_button(root, 600, 400);
        lv_obj_add_event_cb(
            root,
            [](lv_event_t* e) {
                static_cast<TopLayer*>(lv_event_get_user_data(e))->last_key = lv_event_get_key(e);
            },
            LV_EVENT_KEY, this);
        lv_obj_update_layout(lv_layer_top());
    }
    ~TopLayer() {
        lv_obj_delete(root);
    }
};

} // namespace

TEST_CASE_METHOD(CoverFx, "a top-layer screen outranks a dialog under it, Back included",
                 "[key_nav]") {
    lv_obj_t* dialog = helix::ui::modal_alert("Title", "Message");
    REQUIRE(dialog != nullptr);
    process_lvgl(50);
    TopLayer lock;

    keys.press(LV_KEY_RIGHT);
    CHECK(keys.focused() == lock.button);
    keys.press(LV_KEY_ESC);
    CHECK(lock.last_key == LV_KEY_ESC);
    CHECK(ModalStack::instance().top_dialog() == dialog); // Back never reached it

    Modal::hide(dialog);
    process_lvgl(400);
}

TEST_CASE_METHOD(CoverFx, "a dialog raised onto the top layer outranks the screen below it",
                 "[key_nav]") {
    TopLayer tour;
    lv_obj_t* dialog = helix::ui::modal_alert("Title", "Message");
    REQUIRE(dialog != nullptr);
    process_lvgl(50);
    lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
    REQUIRE(backdrop != nullptr);
    lv_obj_set_parent(backdrop, lv_layer_top()); // as the crash report does

    keys.press(LV_KEY_RIGHT);
    CHECK(in_dialog_tree(keys.focused(), dialog));

    Modal::hide(dialog);
    process_lvgl(400);
}

std::string selected_key(lv_obj_t* board) {
    const uint32_t id = lv_buttonmatrix_get_selected_button(board);
    const char* text = lv_buttonmatrix_get_button_text(board, id);
    return text != nullptr ? text : "";
}

TEST_CASE_METHOD(CoverFx,
                 "A closing keyboard hands the keys to its field; the lock screen outranks it",
                 "[key_nav]") {
    auto& kb = KeyboardManager::instance();
    kb.init(test_screen());
    kb.register_textarea(lv_textarea_create(layout)); // first in the group and the layer
    lv_obj_t* field = lv_textarea_create(layout);
    lv_obj_set_pos(field, 300, 20);
    lv_textarea_set_one_line(field, true);
    kb.register_textarea(field);
    UITest::init(test_screen());
    // The keys come back while the keyboard still slides out.
    helix::DisplaySettingsManager::instance().set_animations_enabled(true);
    lv_group_focus_obj(field); // as a touch does
    REQUIRE(kb.is_visible());
    keys.press(LV_KEY_ESC);
    process_lvgl(400);
    // Back, then OK on the keyboard's own Return and Close keys, which act on the press.
    for (const char* closer : {"", ICON_KEYBOARD_RETURN, ICON_KEYBOARD_CLOSE}) {
        CAPTURE(closer);
        keys.press(LV_KEY_ENTER);
        lv_obj_t* board = kb.get_instance();
        REQUIRE(keys.focused() == board);
        if (!*closer) {
            keys.press(LV_KEY_ENTER); // a first key is selected, touchscreen or not
            CHECK(std::string(lv_textarea_get_text(field)) == "q");
        }
        for (int i = 0; *closer && i < 60 && closer != selected_key(board); ++i) {
            keys.press(i % 12 == 11 ? LV_KEY_DOWN : LV_KEY_RIGHT);
        }
        keys.press(*closer ? LV_KEY_ENTER : LV_KEY_ESC);
        process_lvgl(400);
        CHECK_FALSE(kb.is_visible());
        CHECK(keys.focused() == field);
    }
    keys.press(LV_KEY_ENTER);
    helix::ScopeExit reset_keyboard([] {
        UITest::cleanup();
        KeyboardManager::instance().reset();
        helix::ui::UpdateQueue::instance().drain();
    });
    REQUIRE(kb.is_visible());
    TopLayer lock;

    keys.press(LV_KEY_RIGHT);
    CHECK(keys.focused() == lock.button);
    keys.press(LV_KEY_ESC);
    CHECK(lock.last_key == LV_KEY_ESC);
    CHECK(kb.is_visible()); // Back went to the lock screen, not the keyboard under it
}

TEST_CASE_METHOD(CoverFx, "a closing dialog's backdrop never takes the keys", "[key_nav]") {
    lv_obj_t* dialog = helix::ui::modal_alert("Title", "Message");
    REQUIRE(dialog != nullptr);
    process_lvgl(50);
    lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
    REQUIRE(backdrop != nullptr);
    Modal::hide(dialog);
    REQUIRE(ModalStack::instance().top_dialog() == nullptr);
    REQUIRE(ModalStack::instance().backdrop_for_backdrop(backdrop)); // still fading out

    keys.press(LV_KEY_RIGHT);
    CHECK(keys.focused() == home_button);
    process_lvgl(400);
}

#if LV_USE_SDL
// A key from SDL's event loop (a TV remote on Android, arrows on a desktop) reaches the
// navigator through LVGL's SDL keyboard, which the navigator wraps.
TEST_CASE_METHOD(KeyNavFx, "an SDL arrow key moves focus through the wrapped SDL keyboard",
                 "[key_nav]") {
    lv_indev_t* sdl_keys = lv_sdl_keyboard_create();
    REQUIRE(sdl_keys != nullptr);
    lv_indev_set_group(sdl_keys, keys.group());
    KeyNavigator::instance().attach(sdl_keys);

    SDL_Event ev{};
    ev.type = SDL_KEYDOWN;
    ev.key.windowID = UINT32_MAX;
    ev.key.keysym.sym = SDLK_RIGHT;
    lv_sdl_keyboard_handler(&ev);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(keys.focused() == navbar[0]);

    lv_sdl_keyboard_handler(&ev);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(keys.focused() == grid[0][0]);

    lv_indev_delete(sdl_keys);
}

// Android's Back (a TV remote's, a phone's button or gesture) is an SDL key event, so even
// a press and release inside one frame reaches the navigator as Escape.
TEST_CASE_METHOD(KeyNavFx, "Android Back through the SDL keyboard is the navigator's Back",
                 "[key_nav]") {
    lv_indev_t* sdl_keys = lv_sdl_keyboard_create();
    REQUIRE(sdl_keys != nullptr);
    lv_indev_set_group(sdl_keys, keys.group());
    KeyNavigator::instance().attach(sdl_keys);
    int root_backs = 0;
    KeyNavigator::instance().set_root_back_handler([&root_backs] { ++root_backs; });

    SDL_Event ev{};
    ev.type = SDL_KEYDOWN;
    ev.key.windowID = UINT32_MAX;
    ev.key.keysym.sym = SDLK_AC_BACK;
    lv_sdl_keyboard_handler(&ev);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(root_backs == 1);

    // Android repeats a held key; a held Back still acts once.
    ev.key.repeat = 1;
    lv_sdl_keyboard_handler(&ev);
    lv_sdl_keyboard_handler(&ev);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(root_backs == 1);

    KeyNavigator::instance().set_root_back_handler(nullptr);
    lv_indev_delete(sdl_keys);
}
#endif
