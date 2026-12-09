// SPDX-License-Identifier: GPL-3.0-or-later
// Interaction tests for the Security settings overlay: what the Set, Change and Remove PIN
// rows leave stored after the PIN pad is driven, and what the Auto-lock switch stores.

#include "ui_nav_manager.h"
#include "ui_pin_entry_modal.h"
#include "ui_settings_security.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/lock_manager_test_access.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "lock_manager.h"

#include <array>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using Result = helix::PinAttempt::Result;

namespace {

struct SecurityInteractionFixture : LVGLUITestFixture {
    std::array<lv_obj_t*, kUiPanelCount> panels{};

    SecurityInteractionFixture() {
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
        LockManagerTestAccess::reset(LockManager::instance());
        LockManager::instance().remove_pin();
        LockManager::instance().init_subjects();
        open();
    }

    ~SecurityInteractionFixture() {
        PinEntryModal::dismiss();
        pump();
        StaticPanelRegistry::instance().destroy_all();
        LockManager::instance().remove_pin();
        LockManagerTestAccess::reset(LockManager::instance());
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    using PinEntryModal = helix::ui::PinEntryModal;

    void open() {
        REQUIRE(helix::settings::get_security_settings_overlay().show(lv_screen_active()));
        pump();
    }

    void pump() {
        for (int i = 0; i < 4; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    lv_obj_t* named(const char* name) {
        lv_obj_t* o = lv_obj_find_by_name(lv_screen_active(), name);
        REQUIRE(o != nullptr);
        return o;
    }

    void tap(const char* name) {
        lv_obj_send_event(named(name), LV_EVENT_CLICKED, nullptr);
        pump();
    }

    /// Types the digits on the open PIN pad and presses its confirm key.
    void type_pin(const std::string& digits) {
        for (char c : digits) {
            const std::string key = std::string("pin_digit_") + c;
            lv_obj_send_event(named(key.c_str()), LV_EVENT_CLICKED, nullptr);
        }
        tap("pin_confirm");
    }

    bool accepts(const std::string& pin) {
        return LockManager::instance().attempt_pin(pin, PinSource::Local).result ==
               Result::Accepted;
    }
};

} // namespace

TEST_CASE_METHOD(SecurityInteractionFixture,
                 "Security: Set PIN stores the PIN once the confirmation matches",
                 "[security_settings][ui_interaction][panel_interaction]") {
    REQUIRE_FALSE(LockManager::instance().has_pin());

    tap("row_set_pin");
    type_pin("4821");
    CHECK_FALSE(LockManager::instance().has_pin()); // the confirmation is still owed
    type_pin("4821");

    CHECK(LockManager::instance().has_pin());
    CHECK(accepts("4821"));
}

TEST_CASE_METHOD(SecurityInteractionFixture, "Security: a mismatched confirmation stores no PIN",
                 "[security_settings][ui_interaction][panel_interaction]") {
    tap("row_set_pin");
    type_pin("4821");
    type_pin("4822");

    CHECK_FALSE(LockManager::instance().has_pin());
}

TEST_CASE_METHOD(SecurityInteractionFixture, "Security: Remove PIN with the wrong PIN keeps it",
                 "[security_settings][ui_interaction][panel_interaction]") {
    REQUIRE(LockManager::instance().set_pin("4821"));
    const std::string record = LockManagerTestAccess::pin_hash(LockManager::instance());

    tap("row_remove_pin");
    type_pin("0000");

    CHECK(LockManager::instance().has_pin());
    CHECK(LockManagerTestAccess::pin_hash(LockManager::instance()) == record);
}

TEST_CASE_METHOD(SecurityInteractionFixture, "Security: Remove PIN with the right PIN removes it",
                 "[security_settings][ui_interaction][panel_interaction]") {
    REQUIRE(LockManager::instance().set_pin("4821"));

    tap("row_remove_pin");
    type_pin("4821");

    CHECK_FALSE(LockManager::instance().has_pin());
}

TEST_CASE_METHOD(SecurityInteractionFixture,
                 "Security: Change PIN asks for the current PIN, then sets the new one",
                 "[security_settings][ui_interaction][panel_interaction]") {
    REQUIRE(LockManager::instance().set_pin("4821"));

    tap("row_change_pin");
    type_pin("4821"); // current
    type_pin("9034"); // new
    type_pin("9034"); // confirm

    CHECK(accepts("9034"));
    CHECK_FALSE(accepts("4821"));
}

TEST_CASE_METHOD(SecurityInteractionFixture,
                 "Security: Change PIN with the wrong current PIN changes nothing",
                 "[security_settings][ui_interaction][panel_interaction]") {
    REQUIRE(LockManager::instance().set_pin("4821"));
    const std::string record = LockManagerTestAccess::pin_hash(LockManager::instance());

    tap("row_change_pin");
    type_pin("1111"); // wrong current
    // If this were taken for the new PIN, these two entries would store it.
    type_pin("9034");
    type_pin("9034");

    CHECK(LockManagerTestAccess::pin_hash(LockManager::instance()) == record);
}

TEST_CASE_METHOD(SecurityInteractionFixture,
                 "Security: the Auto-lock switch stores its state and a reopened overlay shows it",
                 "[security_settings][ui_interaction][panel_interaction]") {
    REQUIRE(LockManager::instance().set_pin("4821"));
    NavigationManager::instance().go_back();
    pump();
    open();

    lv_obj_t* toggle = lv_obj_find_by_name(named("row_auto_lock"), "toggle");
    REQUIRE(toggle != nullptr);
    REQUIRE_FALSE(LockManager::instance().auto_lock_enabled());

    lv_obj_add_state(toggle, LV_STATE_CHECKED);
    lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK(LockManager::instance().auto_lock_enabled());

    NavigationManager::instance().go_back();
    pump();
    open();
    toggle = lv_obj_find_by_name(named("row_auto_lock"), "toggle");
    CHECK(lv_obj_has_state(toggle, LV_STATE_CHECKED));

    lv_obj_remove_state(toggle, LV_STATE_CHECKED);
    lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK_FALSE(LockManager::instance().auto_lock_enabled());
}
