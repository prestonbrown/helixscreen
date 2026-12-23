// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// PrintExcludeObjectManager::handle_object_long_press(): what opens the confirmation, and how
// every way of closing it resolves the pending guard.

#include "../../include/core/update_queue.h"
#include "../../include/moonraker_api.h"
#include "../../include/printer_state.h"
#include "../../include/ui_print_exclude_object_manager.h"
#include "../lvgl_ui_test_fixture.h"
#include "printer_excluded_objects_state.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

/// Real manager over the fixture's PrinterState/API. gcode_viewer is nullptr —
/// every viewer-touching branch is guarded by `if (gcode_viewer_)`, which keeps
/// the test out of the widget graph without changing any decision under test.
struct LongPressHarness {
    LVGLUITestFixture& fx;
    std::unique_ptr<PrintExcludeObjectManager> manager;

    explicit LongPressHarness(LVGLUITestFixture& f) : fx(f) {
        manager = std::make_unique<PrintExcludeObjectManager>(fx.api(), fx.state(), nullptr);
        manager->init();
        // observe<int> defers its initial-value callback through UpdateQueue;
        // drain it so the first real drain isn't carrying a STANDBY fire-on-subscribe.
        UpdateQueue::instance().drain();
    }

    ~LongPressHarness() {
        manager->clear_excluded_objects();
        manager->deinit();
        manager.reset();
        // state() is the GLOBAL PrinterState, and the defined/excluded object sets
        // are plain members that init_subjects() does not touch — so anything left
        // here survives into the next test (and into unrelated ones), where a
        // manager syncs it on init and silently rejects a long-press.
        fx.state().excluded_objects_state().set_excluded_objects({});
        fx.state().excluded_objects_state().set_defined_objects({});
        UpdateQueue::instance().drain();
    }

    /// Populate what the slicer's EXCLUDE_OBJECT_DEFINE markers would have set.
    void define_objects(const std::vector<std::string>& names) {
        fx.state().excluded_objects_state().set_defined_objects(names);
        UpdateQueue::instance().drain();
    }
};

} // namespace

namespace {

lv_obj_t* open_dialog() {
    return Modal::get_top();
}

void click(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "a dismissed exclude confirm does not lock exclusion",
                 "[exclude_object][long_press][dismiss]") {
    LongPressHarness h(*this);
    h.define_objects({"Part_1", "Part_2"});

    h.manager->handle_object_long_press("Part_1");
    process_lvgl(20);
    lv_obj_t* first = open_dialog();
    REQUIRE(first != nullptr);
    REQUIRE(h.manager->get_pending_object() == "Part_1");
    // The allocator may hand the next dialog the freed one's address, so its
    // deletion is what proves the second confirmation is a new one. Static, so
    // a dialog that outlives the case still has a flag to write to.
    static bool first_deleted;
    first_deleted = false;
    lv_obj_add_event_cb(
        first, [](lv_event_t* e) { *static_cast<bool*>(lv_event_get_user_data(e)) = true; },
        LV_EVENT_DELETE, &first_deleted);

    SECTION("backdrop tap") {
        click(ModalStack::instance().backdrop_for(first));
    }
    SECTION("ESC key") {
        uint32_t key = LV_KEY_ESC;
        lv_obj_send_event(ModalStack::instance().backdrop_for(first), LV_EVENT_KEY, &key);
    }
    SECTION("programmatic hide") {
        Modal::hide(first);
    }
    SECTION("hot-reload rebuild") {
        Modal::rebuild_top();
    }
    SECTION("Cancel button") {
        click(lv_obj_find_by_name(first, "btn_secondary"));
    }
    process_lvgl(400);

    CHECK(h.manager->get_pending_object().empty());
    CHECK_FALSE(h.manager->has_pending_timer());

    // The next request reaches a fresh confirmation.
    h.manager->handle_object_long_press("Part_2");
    process_lvgl(20);
    CHECK(h.manager->get_pending_object() == "Part_2");
    lv_obj_t* second = open_dialog();
    REQUIRE(second != nullptr);
    CHECK(first_deleted);
}

TEST_CASE_METHOD(LVGLUITestFixture, "confirming the exclude still starts the undo window",
                 "[exclude_object][long_press][dismiss]") {
    LongPressHarness h(*this);
    h.define_objects({"Part_1", "Part_2"});

    h.manager->handle_object_long_press("Part_1");
    process_lvgl(20);
    lv_obj_t* dialog = open_dialog();
    REQUIRE(dialog != nullptr);

    click(lv_obj_find_by_name(dialog, "btn_primary"));
    process_lvgl(400);

    // The close that follows Confirm must not be read as a cancel.
    CHECK(h.manager->get_pending_object() == "Part_1");
    CHECK(h.manager->has_pending_timer());
    CHECK_FALSE(Modal::any_visible());
}
