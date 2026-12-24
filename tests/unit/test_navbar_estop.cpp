// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_component_keypad.h"
#include "ui_effects.h"
#include "ui_keyboard_manager.h"
#include "ui_lock_screen.h"
#include "ui_modal.h"
#include "ui_motors_off.h"
#include "ui_nav_manager.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "safety_settings_manager.h"
#include "theme_manager.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <sstream>
#include <string>

#include "../catch_amalgamated.hpp"

// The navbar carries the one E-stop while a job holds the machine.
//
// The navbar keeps a slot; the button itself lives on the screen over that slot,
// so it stays bright and tappable above overlay and keypad backdrops, which dim
// the rest of the navbar. An open modal covers it, like the rest of the navbar. Every panel and
// overlay sits beside the navbar. Screens that cover the navbar (lock screen, fullscreen camera)
// carry their own.

namespace {

std::string read_xml(const std::string& path) {
    std::ifstream file(path);
    REQUIRE(file.is_open());
    std::stringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}

/// The keyboard manager initialized on @p parent for one test, reset after.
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

struct NavbarFixture : public LVGLUITestFixture {
    NavbarFixture() {
        estop_visible_ = lv_xml_get_subject(nullptr, "estop_visible");
        REQUIRE(estop_visible_ != nullptr);
        saved_ = lv_subject_get_int(estop_visible_);
        navbar_ = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "navigation_bar", nullptr));
        REQUIRE(navbar_ != nullptr);
        slot_ = lv_obj_find_by_name(navbar_, "nav_estop_slot");
        REQUIRE(slot_ != nullptr);
        NavigationManager::instance().wire_events(navbar_);
        estop_ = NavigationManager::instance().navbar_estop();
        REQUIRE(estop_ != nullptr);
    }
    ~NavbarFixture() override {
        lv_subject_set_int(estop_visible_, saved_);
        helix::ui::UpdateQueue::instance().drain();
    }

    void set_visible(int v) {
        lv_subject_set_int(estop_visible_, v);
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_update_layout(test_screen());
    }

    static int32_t index_of(lv_obj_t* obj) {
        return static_cast<int32_t>(lv_obj_get_index(obj));
    }

    lv_subject_t* estop_visible_ = nullptr;
    int saved_ = 0;
    lv_obj_t* navbar_ = nullptr;
    lv_obj_t* slot_ = nullptr;
    lv_obj_t* estop_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(NavbarFixture, "navbar E-stop fires the emergency stop callback",
                 "[estop_navbar][navigation]") {
    lv_event_cb_t estop_cb = lv_xml_get_event_cb(nullptr, "emergency_stop_clicked");
    REQUIRE(estop_cb != nullptr);
    bool wired = false;
    for (uint32_t i = 0; i < lv_obj_get_event_count(estop_); ++i) {
        lv_event_dsc_t* dsc = lv_obj_get_event_dsc(estop_, i);
        if (lv_event_dsc_get_cb(dsc) == estop_cb) {
            wired = true;
        }
    }
    CHECK(wired);
}

TEST_CASE_METHOD(NavbarFixture, "navbar E-stop survives a panel switch",
                 "[estop_navbar][navigation]") {
    // Switching panels hides every stray screen child as a stale overlay; the
    // E-stop is not one and must stay up.
    auto& nav = NavigationManager::instance();
    lv_obj_t* panels[kUiPanelCount] = {nullptr};
    panels[static_cast<int>(PanelId::Home)] = lv_obj_create(test_screen());
    panels[static_cast<int>(PanelId::Settings)] = lv_obj_create(test_screen());
    nav.set_panels(panels);
    set_visible(1);
    REQUIRE_FALSE(lv_obj_is_hidden(estop_));

    // A tap on a nav button switches the panel.
    lv_obj_send_event(lv_obj_find_by_name(navbar_, "nav_btn_settings"), LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(nav.get_active() == PanelId::Settings);
    CHECK_FALSE(lv_obj_is_hidden(estop_));

    // Closing an overlay sweeps stray screen children the same way.
    lv_obj_t* overlay = lv_obj_create(test_screen());
    lv_obj_set_hidden(overlay, true);
    nav.register_overlay_instance(overlay, nullptr);
    nav.push_overlay(overlay);
    helix::ui::UpdateQueue::instance().drain();
    nav.go_back();
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(lv_obj_is_hidden(estop_));

    // A tap on a nav button behind an open overlay's backdrop reaches the button.
    nav.push_overlay(overlay);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(50);
    // The hit test reads computed coordinates, and nothing renders this screen.
    lv_obj_update_layout(test_screen());
    lv_area_t home;
    lv_obj_get_coords(lv_obj_find_by_name(navbar_, "nav_btn_home"), &home);
    UITest::init(test_screen());
    REQUIRE(UITest::click_at((home.x1 + home.x2) / 2, (home.y1 + home.y2) / 2));
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(nav.get_active() == PanelId::Home);
    CHECK_FALSE(lv_obj_is_hidden(estop_));
    nav.unregister_overlay_instance(overlay);
}

TEST_CASE_METHOD(NavbarFixture, "an open modal covers the navbar E-stop",
                 "[estop_navbar][navigation][modal_covers_navbar]") {
    ScopedKeyboard keyboard(test_screen());
    set_visible(1);
    lv_obj_update_layout(test_screen());
    lv_area_t button;
    lv_obj_get_coords(estop_, &button);
    lv_point_t tap{(button.x1 + button.x2) / 2, (button.y1 + button.y2) / 2};
    REQUIRE(lv_indev_search_obj(test_screen(), &tap) == estop_);

    bool dismissed = false;
    helix::ui::ConfirmOptions opts;
    opts.on_dismiss = [&dismissed] { dismissed = true; };
    lv_obj_t* dialog =
        helix::ui::modal_confirm("Title", "Message", ModalSeverity::Info, "OK", [] {}, opts);
    REQUIRE(dialog != nullptr);
    lv_obj_t* backdrop = lv_obj_get_parent(dialog);
    REQUIRE(backdrop != nullptr);
    REQUIRE(lv_obj_get_parent(backdrop) == lv_obj_get_parent(estop_));
    CHECK(index_of(backdrop) > index_of(estop_));

    // A tap on the E-stop's spot reaches the backdrop, never the button. The plain
    // backdrop a tripped blur breaker falls back to has no size until a layout pass.
    lv_obj_update_layout(test_screen());
    lv_obj_t* hit = lv_indev_search_obj(test_screen(), &tap);
    CHECK(hit == backdrop);

    // A keypad or overlay raised while the modal is open leaves it covered.
    lv_obj_t* other = lv_obj_create(test_screen());
    helix::ui::bring_to_front(other);
    CHECK(index_of(estop_) < index_of(backdrop));
    helix::ui::safe_delete(other);

    // So does a keyboard opened from the dialog.
    KeyboardManager::instance().show(lv_textarea_create(dialog));
    REQUIRE(KeyboardManager::instance().is_visible());
    CHECK(index_of(estop_) < index_of(backdrop));
    KeyboardManager::instance().hide();
    lv_obj_update_layout(test_screen());

    // The backdrop takes the tap and, for a dismissible modal, closes it.
    REQUIRE(hit != nullptr);
    lv_obj_send_event(hit, LV_EVENT_CLICKED, nullptr);
    process_lvgl(400);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(dismissed);
    CHECK_FALSE(Modal::any_visible());

    // Closed, the navbar is live again.
    CHECK(lv_indev_search_obj(test_screen(), &tap) == estop_);
}

TEST_CASE_METHOD(NavbarFixture, "navbar E-stop stays reachable above the keyboard",
                 "[estop_navbar][navigation]") {
    // The keyboard spans the bottom of the screen, navbar included, which is
    // where the E-stop sits.
    ScopedKeyboard keyboard(test_screen());

    set_visible(1);
    lv_obj_t* textarea = lv_textarea_create(test_screen());
    KeyboardManager::instance().show(textarea);
    lv_obj_t* kb = KeyboardManager::instance().get_instance();
    REQUIRE(kb != nullptr);
    REQUIRE(lv_obj_get_parent(kb) == lv_obj_get_parent(estop_));
    REQUIRE_FALSE(lv_obj_is_hidden(kb));
    lv_obj_update_layout(test_screen());

    // Visible, clear of every key, and above the keyboard in z.
    lv_area_t kb_area, button, slot;
    lv_obj_get_coords(kb, &kb_area);
    lv_obj_get_coords(estop_, &button);
    lv_obj_get_coords(slot_, &slot);
    REQUIRE(slot.y2 >= kb_area.y1); // the premise: the keyboard covers the slot
    CHECK_FALSE(lv_obj_is_hidden(estop_));
    CHECK(button.y2 < kb_area.y1);
    CHECK(button.y1 >= 0);
    CHECK(button.x1 == slot.x1);
    CHECK(index_of(estop_) > index_of(kb));

    // Closed, the keyboard hands the E-stop back to its slot.
    KeyboardManager::instance().hide();
    lv_obj_update_layout(test_screen());
    lv_obj_get_coords(estop_, &button);
    CHECK(button.y1 == slot.y1);
}

TEST_CASE_METHOD(NavbarFixture,
                 "a modal closing over a portrait keyboard leaves the E-stop under it",
                 "[estop_navbar][navigation][modal_covers_navbar]") {
    lv_obj_set_size(navbar_, lv_obj_get_width(test_screen()), 70);
    lv_obj_align(navbar_, LV_ALIGN_BOTTOM_MID, 0, 0);
    ScopedKeyboard keyboard(test_screen());

    set_visible(1);
    lv_obj_t* textarea = lv_textarea_create(test_screen());
    KeyboardManager::instance().show(textarea);
    lv_obj_t* kb = KeyboardManager::instance().get_instance();
    REQUIRE(kb != nullptr);
    REQUIRE(index_of(estop_) < index_of(kb));

    lv_obj_t* dialog =
        helix::ui::modal_confirm("Title", "Message", ModalSeverity::Info, "OK", [] {});
    REQUIRE(dialog != nullptr);
    Modal::hide(dialog);
    process_lvgl(400);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(Modal::any_visible());

    CHECK(index_of(estop_) < index_of(kb));
    KeyboardManager::instance().hide();
}

TEST_CASE_METHOD(NavbarFixture, "a navbar E-stop built while a modal is open sits under it",
                 "[estop_navbar][navigation][modal_covers_navbar]") {
    set_visible(1);
    lv_obj_t* dialog =
        helix::ui::modal_confirm("Title", "Message", ModalSeverity::Info, "OK", [] {});
    REQUIRE(dialog != nullptr);
    lv_obj_t* backdrop = lv_obj_get_parent(dialog);

    // A navbar rebuild with the modal still up builds a fresh E-stop.
    lv_obj_t* rebuilt =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "navigation_bar", nullptr));
    REQUIRE(rebuilt != nullptr);
    NavigationManager::instance().wire_events(rebuilt);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* fresh = NavigationManager::instance().navbar_estop();
    REQUIRE(fresh != nullptr);
    REQUIRE(lv_obj_get_parent(fresh) == lv_obj_get_parent(backdrop));
    CHECK(index_of(fresh) < index_of(backdrop));

    Modal::hide(dialog);
    process_lvgl(400);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_update_layout(test_screen());
    lv_area_t button;
    lv_obj_get_coords(fresh, &button);
    lv_point_t tap{(button.x1 + button.x2) / 2, (button.y1 + button.y2) / 2};
    CHECK(lv_indev_search_obj(test_screen(), &tap) == fresh);
}

TEST_CASE_METHOD(NavbarFixture, "a printer switch leaves exactly one navbar E-stop",
                 "[estop_navbar][navigation]") {
    auto& nav = NavigationManager::instance();
    auto count_estops = [&]() {
        int n = 0;
        for (uint32_t i = 0; i < lv_obj_get_child_count(test_screen()); ++i) {
            lv_obj_t* child = lv_obj_get_child(test_screen(), static_cast<int32_t>(i));
            const char* name = lv_obj_get_name(child);
            if (name && std::string(name) == "nav_btn_estop") {
                ++n;
            }
        }
        return n;
    };
    for (int i = 0; i < 2; ++i) {
        nav.deinit_subjects();
        nav.init();
        nav.wire_events(navbar_);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }
    CHECK(count_estops() == 1);
    lv_obj_t* current = nav.navbar_estop();
    REQUIRE(current != nullptr);
    CHECK(helix::ui::is_screen_chrome(current));
    set_visible(1);
    CHECK_FALSE(lv_obj_is_hidden(current));
    set_visible(0);
    CHECK(lv_obj_is_hidden(current));
}

// The spools-on-the-bed button keeps a bed-drying latch visible beside overlays.

namespace {

struct DryingNavbarFixture : public NavbarFixture {
    DryingNavbarFixture() {
        const bool published = lv_xml_get_subject(nullptr, "bed_drying_state") != nullptr;
        drying_state_ = helix::test::xml_stand_in("bed_drying_state", 0);
        if (!published) {
            // The navbar binds at creation, so rebuild it against the stand-in.
            auto& nav = NavigationManager::instance();
            nav.deinit_subjects();
            nav.init();
            navbar_ =
                static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "navigation_bar", nullptr));
            nav.wire_events(navbar_);
            helix::ui::UpdateQueue::instance().drain();
            // The rebuild replaced the navbar the base fixture looked up.
            slot_ = lv_obj_find_by_name(navbar_, "nav_estop_slot");
            estop_ = nav.navbar_estop();
            REQUIRE(estop_ != nullptr);
        }
        saved_drying_ = lv_subject_get_int(drying_state_);
        drying_slot_ = lv_obj_find_by_name(navbar_, "nav_drying_slot");
        REQUIRE(drying_slot_ != nullptr);
        drying_ = NavigationManager::instance().navbar_drying();
        REQUIRE(drying_ != nullptr);
    }
    ~DryingNavbarFixture() override {
        lv_subject_set_int(drying_state_, saved_drying_);
        helix::ui::UpdateQueue::instance().drain();
    }

    void set_latched(int state) {
        lv_subject_set_int(drying_state_, state);
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_update_layout(test_screen());
    }

    lv_subject_t* drying_state_ = nullptr;
    int saved_drying_ = 0;
    lv_obj_t* drying_slot_ = nullptr;
    lv_obj_t* drying_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(DryingNavbarFixture, "navbar drying button shows beside the E-stop while latched",
                 "[estop_navbar][bed_drying][navigation]") {
    set_latched(0);
    CHECK(lv_obj_is_hidden(drying_));
    CHECK(lv_obj_is_hidden(drying_slot_));

    set_latched(4); // any non-idle run state
    set_visible(1);
    CHECK_FALSE(lv_obj_is_hidden(drying_));
    CHECK_FALSE(lv_obj_is_hidden(drying_slot_));
    lv_area_t slot, button, estop;
    lv_obj_get_coords(drying_slot_, &slot);
    lv_obj_get_coords(drying_, &button);
    lv_obj_get_coords(estop_, &estop);
    CHECK(button.x1 == slot.x1);
    CHECK(button.y1 == slot.y1);
    const bool overlap = button.x1 <= estop.x2 && estop.x1 <= button.x2 && button.y1 <= estop.y2 &&
                         estop.y1 <= button.y2;
    CHECK_FALSE(overlap);

    // Both stay above an overlay backdrop.
    auto& nav = NavigationManager::instance();
    NavigationManagerTestAccess::adopt_overlay_backdrop(nav, test_screen());
    lv_obj_t* backdrop = NavigationManagerTestAccess::overlay_backdrop(nav);
    REQUIRE(backdrop != nullptr);
    CHECK(index_of(drying_) > index_of(backdrop));
    CHECK(index_of(estop_) > index_of(backdrop));
    CHECK_FALSE(lv_obj_is_hidden(drying_));
    CHECK(helix::ui::is_screen_chrome(drying_));

    // The button does what the banner does.
    CHECK(read_xml("ui_xml/components/navbar_drying.xml")
              .find("callback=\"on_bed_drying_banner_clicked\"") != std::string::npos);

    set_latched(0);
    CHECK(lv_obj_is_hidden(drying_));
}

// the shared motors-off confirm sends M84 only on confirm.
//
// The helper owns the dialog, the M84 send and the guard's lifecycle; the
// test drives the real ConfirmationModal buttons over a mock client, so a
// wording or wiring regression that reaches the wrong button - or no button -
// shows up as a missing or spurious script in the client's history.
//
// With the Safety setting "Confirm disabling motors" off, the helper sends
// M84 itself and no dialog opens.

namespace {

class MotorsOffFixture : public LVGLUITestFixture {
  public:
    MotorsOffFixture() {
        helix::ui::modal_init_subjects();
        set_moonraker_api(&api);
        client.clear_gcode_script_history();
    }

    ~MotorsOffFixture() override {
        set_moonraker_api(previous_api_);
        if (lv_obj_t* top = Modal::get_top()) {
            Modal::hide(top);
        }
        settle();
    }

    static void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    static void press(lv_obj_t* dialog, const char* name) {
        lv_obj_t* button = lv_obj_find_by_name(dialog, name);
        REQUIRE(button != nullptr);
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
    }

    bool sent_m84() const {
        for (const auto& script : client.gcode_script_history()) {
            if (script.find("M84") != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI api{client, get_printer_state()};
    IMoonrakerAPI* previous_api_ = get_moonraker_api();
};

} // namespace

TEST_CASE_METHOD(MotorsOffFixture, "motors off confirm sends M84", "[controls][motors]") {
    helix::ui::WidgetRef guard;
    helix::ui::show_motors_off_confirm(&api, guard);
    REQUIRE(guard.get() != nullptr);

    press(guard.get(), "btn_primary");
    settle();

    CHECK(sent_m84());
    // The confirm path drops the stored handle, so the caller's next entry is
    // not blocked by a dialog that already closed.
    CHECK(guard.get() == nullptr);
}

TEST_CASE_METHOD(MotorsOffFixture, "motors off skips the dialog when the confirm setting is off",
                 "[controls][motors][safety]") {
    auto& safety = helix::SafetySettingsManager::instance();
    const bool saved = safety.get_motors_off_require_confirmation();
    safety.set_motors_off_require_confirmation(false);

    helix::ui::WidgetRef guard;
    helix::ui::show_motors_off_confirm(&api, guard);
    settle();

    CHECK(guard.get() == nullptr);
    CHECK(Modal::get_top() == nullptr);
    CHECK(sent_m84());

    safety.set_motors_off_require_confirmation(saved);
}
