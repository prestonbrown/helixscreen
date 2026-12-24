// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_exclude_map.cpp
 * @brief The exclude_map widget's wiring of exclude_map_layout.h: blocks and texts per rung,
 *        when it holds the mini map, and that every tap only navigates.
 */

#include "ui_language_refresh.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_panel_print_status.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/print_status_panel_test_access.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "lvgl.h"
#include "panel_widget_manager.h"
#include "printer_excluded_objects_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/exclude_map_widget.h"
#include "system_settings_manager.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

struct ExcludeMapFixture : public LVGLUITestFixture {
    ExcludeMapFixture() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);
        home_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = home_;
        NavigationManager::instance().set_panels(panels);

        PanelWidgetManager::instance().init_widget_subjects();
        reset_state();
    }
    ~ExcludeMapFixture() override {
        NavigationManagerTestAccess::set_panel_stack(NavigationManager::instance(), {home_});
        PrintStatusPanel::destroy_cached_overlay(
            helix::ui::PrintStatusTreeDestroyCause::PanelRegistryTeardown);
        ModalStack::instance().clear();
        reset_state();
        drain();
        process_lvgl(20);
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    void reset_state() {
        objects().clear_objects();
        set_print_active(false);
        drain();
    }
    PrinterExcludedObjectsState& objects() {
        return state().excluded_objects_state();
    }
    void set_print_active(bool on) {
        lv_subject_set_int(state().print_state().get_print_active_subject(), on ? 1 : 0);
        drain();
    }
    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    static void tap(lv_obj_t* obj) {
        lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
    }

    /// @p count objects laid out on a grid, each with a square outline.
    void define_objects(int count) {
        using ObjectInfo = PrinterExcludedObjectsState::ObjectInfo;
        std::vector<ObjectInfo> defined;
        for (int i = 0; i < count; ++i) {
            const float x = 20.0f + static_cast<float>(i % 3) * 60.0f;
            const float y = 20.0f + static_cast<float>(i / 3) * 60.0f;
            defined.push_back(PrinterExcludedObjectsState::make_object_info(
                "OBJ_" + std::to_string(i), glm::vec2{x + 20.0f, y + 20.0f},
                {{x, y}, {x + 40.0f, y}, {x + 40.0f, y + 40.0f}, {x, y + 40.0f}}));
        }
        objects().set_defined_objects_with_geometry(defined);
        drain();
    }
    /// A print of six objects, one skipped and one printing now.
    void print_six() {
        define_objects(6);
        objects().set_excluded_objects({"OBJ_2"});
        objects().set_current_object("OBJ_1");
        set_print_active(true);
    }

    lv_obj_t* home_ = nullptr;
    bool animations_were_enabled_ = true;
};

int subject_int(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

std::string subject_text(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_string(subject);
}

int rung_subject() {
    return subject_int("exclude_map_rung");
}

lv_obj_t* part(PanelWidgetHarness<ExcludeMapWidget>& h, const char* name) {
    lv_obj_t* obj = h.child(name);
    REQUIRE(obj != nullptr);
    return obj;
}

bool hidden(lv_obj_t* obj) {
    return lv_obj_is_hidden(obj);
}

/// Whether an object draws: it and every ancestor up to the widget root is unhidden.
bool shown(lv_obj_t* obj) {
    for (lv_obj_t* o = obj; o != nullptr; o = lv_obj_get_parent(o)) {
        if (hidden(o))
            return false;
    }
    return true;
}

/// The mini map views the tile holds: children of its host.
uint32_t map_children(PanelWidgetHarness<ExcludeMapWidget>& h) {
    return lv_obj_get_child_count(part(h, "exclude_map_host"));
}

struct Box {
    int w;
    int h;
    SizeRung rung;
};

constexpr Box kGlance{55, 54, SizeRung::Glance};
constexpr Box kStrip{114, 54, SizeRung::Strip};
constexpr Box kColumn{55, 113, SizeRung::Column};
constexpr Box kCell{114, 113, SizeRung::Cell};
constexpr Box kWide{234, 113, SizeRung::Wide};
constexpr Box kFull{234, 232, SizeRung::Full};

} // namespace

TEST_CASE_METHOD(ExcludeMapFixture,
                 "exclude_map: each box lands on its rung and shows exactly its blocks",
                 "[widget_size][exclude_map]") {
    print_six();
    PanelWidgetHarness<ExcludeMapWidget> h(test_screen(), "exclude_map", state());
    struct Row {
        Box box;
        bool glance, strip, content, name, skip;
    };
    const Row rows[] = {
        {kGlance, true, false, false, false, false}, {kStrip, false, true, false, false, false},
        {kColumn, false, false, true, false, false}, {kCell, false, false, true, false, false},
        {kWide, false, false, true, true, false},    {kFull, false, false, true, true, true},
    };
    for (const auto& r : rows) {
        INFO(r.box.w << "x" << r.box.h);
        h.resize(1, 1, r.box.w, r.box.h);
        CHECK(rung_subject() == static_cast<int>(r.box.rung));
        CHECK(subject_int("exclude_map_placeholder") == 0);
        CHECK_FALSE(shown(part(h, "exclude_map_placeholder")));
        CHECK(shown(part(h, "exclude_map_glance")) == r.glance);
        CHECK(shown(part(h, "exclude_map_strip")) == r.strip);
        CHECK(shown(part(h, "exclude_map_content")) == r.content);
        CHECK(shown(part(h, "exclude_map_now_name")) == r.name);
        CHECK(shown(part(h, "exclude_map_skip_button")) == r.skip);
    }
}

TEST_CASE_METHOD(ExcludeMapFixture, "exclude_map: texts follow the rung and the counts",
                 "[widget_size][exclude_map]") {
    print_six();
    PanelWidgetHarness<ExcludeMapWidget> h(test_screen(), "exclude_map", state());

    h.resize(1, 1, kGlance.w, kGlance.h);
    CHECK(subject_text("exclude_map_count_text") == "5/6");

    h.resize(1, 1, kStrip.w, kStrip.h);
    CHECK(subject_text("exclude_map_objects_text") == "6 objects");
    CHECK(subject_text("exclude_map_skipped_text") == "1 skipped");

    h.resize(1, 1, kColumn.w, kColumn.h);
    CHECK(subject_text("exclude_map_count_text") == "5/6");
    CHECK(shown(part(h, "exclude_map_short_count")));
    CHECK_FALSE(shown(part(h, "exclude_map_printing")));

    h.resize(1, 1, kCell.w, kCell.h);
    CHECK(subject_text("exclude_map_printing_text") == "5 of 6 printing");
    CHECK_FALSE(shown(part(h, "exclude_map_short_count")));
    CHECK(shown(part(h, "exclude_map_printing")));

    h.resize(1, 1, kWide.w, kWide.h);
    CHECK(subject_text("exclude_map_current_name") == "OBJ_1");
    CHECK(subject_int("exclude_map_has_current") == 1);
    CHECK(subject_text("exclude_map_skipped_text") == "1 skipped");
    CHECK(shown(part(h, "exclude_map_skipped")));

    objects().set_excluded_objects({"OBJ_2", "OBJ_4"});
    drain();
    CHECK(subject_text("exclude_map_printing_text") == "4 of 6 printing");
    CHECK(subject_text("exclude_map_skipped_text") == "2 skipped");

    objects().set_current_object("OBJ_3");
    drain();
    CHECK(subject_text("exclude_map_current_name") == "OBJ_3");
    objects().set_current_object("");
    drain();
    CHECK(subject_int("exclude_map_has_current") == 0);
    CHECK_FALSE(shown(part(h, "exclude_map_now_name")));
}

TEST_CASE_METHOD(ExcludeMapFixture,
                 "exclude_map: the map exists only at its rungs, active and printing",
                 "[widget_size][exclude_map]") {
    print_six();
    PanelWidgetHarness<ExcludeMapWidget> h(test_screen(), "exclude_map", state());
    h.resize(1, 1, kFull.w, kFull.h);
    CHECK(map_children(h) == 0); // not built before the panel is shown
    h.widget().on_activate();
    CHECK(map_children(h) == 1);

    for (const auto& b : {kGlance, kStrip}) {
        h.resize(1, 1, b.w, b.h);
        CHECK(map_children(h) == 0);
    }
    for (const auto& b : {kColumn, kCell, kWide, kFull}) {
        INFO(b.w << "x" << b.h);
        h.resize(1, 1, b.w, b.h);
        CHECK(map_children(h) == 1);
    }

    SECTION("a hidden home panel keeps no map and a shown one restores it") {
        h.widget().on_deactivate();
        CHECK(map_children(h) == 0);
        objects().set_excluded_objects({"OBJ_0"});
        drain();
        process_lvgl(20);
        CHECK(map_children(h) == 0);
        h.widget().on_activate();
        process_lvgl(20);
        CHECK(map_children(h) == 1);
    }

    SECTION("the print ending turns the tile into a placeholder without the map") {
        set_print_active(false);
        process_lvgl(20);
        CHECK(subject_int("exclude_map_placeholder") == 1);
        CHECK(map_children(h) == 0);
        set_print_active(true);
        process_lvgl(20);
        CHECK(subject_int("exclude_map_placeholder") == 0);
        CHECK(map_children(h) == 1);
    }
}

TEST_CASE_METHOD(ExcludeMapFixture, "exclude_map: a new object count re-decides the tile",
                 "[widget_size][exclude_map]") {
    PanelWidgetHarness<ExcludeMapWidget> h(test_screen(), "exclude_map", state());
    h.resize(1, 1, kFull.w, kFull.h);
    REQUIRE(subject_int("exclude_map_placeholder") == 1);

    define_objects(1);
    set_print_active(true);
    CHECK_FALSE(subject_text("exclude_map_placeholder_text").empty());

    define_objects(6);
    CHECK(subject_int("exclude_map_placeholder") == 0);
    CHECK(rung_subject() == static_cast<int>(SizeRung::Full));
    CHECK(subject_text("exclude_map_printing_text") == "6 of 6 printing");

    // A second digit widens the counts, which the Cell box budgets for.
    h.resize(1, 1, kCell.w, kCell.h);
    REQUIRE(rung_subject() == static_cast<int>(SizeRung::Cell));
    define_objects(12);
    CHECK(subject_text("exclude_map_printing_text") == "12 of 12 printing");
    CHECK(rung_subject() <= static_cast<int>(SizeRung::Cell));
}

TEST_CASE_METHOD(ExcludeMapFixture,
                 "exclude_map: a tap anywhere opens the full map in print status",
                 "[widget_size][exclude_map][actions]") {
    print_six();
    PanelWidgetHarness<ExcludeMapWidget> h(test_screen(), "exclude_map", state());
    h.resize(1, 1, kCell.w, kCell.h);
    REQUIRE(PrintStatusPanel::get_cached_overlay() == nullptr);

    tap(h.root());
    process_lvgl(20);
    drain();
    lv_obj_t* tree = PrintStatusPanel::get_cached_overlay();
    REQUIRE(tree != nullptr);
    CHECK(NavigationManager::instance().is_panel_in_stack(tree));
    CHECK(PrintStatusPanelTestAccess::exclude_open(get_global_print_status_panel()));
}

TEST_CASE_METHOD(ExcludeMapFixture, "exclude_map: Skip objects... opens the map and only navigates",
                 "[widget_size][exclude_map][actions]") {
    print_six();
    PanelWidgetHarness<ExcludeMapWidget> h(test_screen(), "exclude_map", state());
    h.resize(1, 1, kFull.w, kFull.h);
    REQUIRE(shown(part(h, "exclude_map_skip_button")));

    int tile_taps = 0;
    lv_obj_add_event_cb(
        h.root(), [](lv_event_t* e) { ++*static_cast<int*>(lv_event_get_user_data(e)); },
        LV_EVENT_CLICKED, &tile_taps);
    const auto excluded_before = objects().get_excluded_objects();

    tap(part(h, "exclude_map_skip_button"));
    process_lvgl(20);
    drain();
    lv_obj_t* tree = PrintStatusPanel::get_cached_overlay();
    REQUIRE(tree != nullptr);
    CHECK(PrintStatusPanelTestAccess::exclude_open(get_global_print_status_panel()));
    // The button's tap is not also a tap on the tile.
    CHECK(tile_taps == 0);
    CHECK(objects().get_excluded_objects() == excluded_before);
}

TEST_CASE_METHOD(ExcludeMapFixture, "exclude_map: the tree can be deleted under a live map",
                 "[widget_size][exclude_map]") {
    print_six();
    const uint32_t baseline = lv_obj_get_child_count(test_screen());
    SECTION("detach first, then the tree") {
        {
            PanelWidgetHarness<ExcludeMapWidget> h(test_screen(), "exclude_map", state());
            h.widget().on_activate();
            h.resize(1, 1, kFull.w, kFull.h);
            REQUIRE(map_children(h) == 1);
        }
        lv_obj_delete(lv_obj_get_child(test_screen(), -1));
        process_lvgl(30);
        drain();
        CHECK(lv_obj_get_child_count(test_screen()) == baseline);
    }
    SECTION("the tree first, with the map still built") {
        auto h = std::make_unique<PanelWidgetHarness<ExcludeMapWidget>>(test_screen(),
                                                                        "exclude_map", state());
        h->widget().on_activate();
        h->resize(1, 1, kFull.w, kFull.h);
        REQUIRE(map_children(*h) == 1);
        REQUIRE(subject_text("exclude_map_skipped_text") == "1 skipped");
        lv_obj_delete(h->root());
        process_lvgl(30);
        objects().set_excluded_objects({"OBJ_0", "OBJ_2"});
        drain();
        // A widget whose tree died publishes nothing: publishing reads that tree.
        CHECK(subject_text("exclude_map_skipped_text") == "1 skipped");
        h.reset();
        process_lvgl(30);
        CHECK(lv_obj_get_child_count(test_screen()) == baseline);
    }

    // A new widget on the same state builds a live map after the teardown.
    PanelWidgetHarness<ExcludeMapWidget> again(test_screen(), "exclude_map", state());
    again.widget().on_activate();
    again.resize(1, 1, kFull.w, kFull.h);
    CHECK(map_children(again) == 1);
}
