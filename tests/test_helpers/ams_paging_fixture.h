// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The AMS panel opened on a fleet of units, for the overview and unit-view cases.

#pragma once

#include "ui_ams_slot.h"
#include "ui_bypass_spool_widget.h"
#include "ui_filament_path_canvas.h"
#include "ui_humidity_drop.h"
#include "ui_nav_manager.h"
#include "ui_panel_ams.h"
#include "ui_panel_ams_overview.h"
#include "ui_unit_art.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_panel_test_access.h"
#include "ams_state.h"
#include "ams_state_test_access.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "scoped_geometry.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_system_path_plan.h"
#include "theme_manager.h"

#include <array>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace helix::test::paging {

using namespace helix;
using helix::ui::fpath::get_data;

constexpr int kSlotsPerUnit = 4;
constexpr int kOwnNumberBase = 100;

struct UnitSpec {
    std::string name;
    std::string hub;
    bool absent = false;
    int slots = kSlotsPerUnit;
    bool connected = true;
    std::string extruder{}; ///< the Klipper extruder the unit's lanes feed; "" names none
};

inline int subject_value(lv_subject_t* subject) {
    return lv_subject_get_int(subject);
}

class PagedFleet : public AmsBackendMock {
  public:
    PagedFleet() : AmsBackendMock(48) {
        for (int u = 0; u < 12; ++u)
            specs.push_back({"unit_" + std::to_string(u), u < 10 ? "fps" : "fps2", false});
    }

    // Every unit feeds a hub, as an OpenAMS fleet's do.
    [[nodiscard]] PathTopology get_topology() const override {
        return PathTopology::HUB;
    }
    [[nodiscard]] PathTopology get_unit_topology(int) const override {
        return PathTopology::HUB;
    }

    AmsSystemInfo get_system_info() const override {
        ++info_reads;
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        info.units.clear();
        int first_slot = 0;
        for (size_t pos = 0; pos < specs.size(); ++pos) {
            AmsUnit unit;
            // The unit's own number is not its position, as on a backend that numbers its
            // units from elsewhere: the paging screen must key the viewed unit and the
            // env chip on this one.
            unit.unit_index = own_number_base + static_cast<int>(pos);
            unit.name = specs[pos].name;
            unit.display_name = "Box " + specs[pos].name;
            unit.hub_id = specs[pos].hub;
            unit.absent = specs[pos].absent;
            unit.connected = specs[pos].connected;
            unit.slot_count = specs[pos].slots;
            unit.first_slot_global_index = first_slot;
            first_slot += specs[pos].slots;
            EnvironmentData env;
            env.temperature_c = 20.0f + static_cast<float>(pos);
            env.humidity_pct = 30.0f + static_cast<float>(pos);
            env.has_humidity = true;
            unit.environment = env;
            for (int s = 0; s < specs[pos].slots; ++s) {
                SlotInfo slot;
                slot.slot_index = s;
                slot.global_index = unit.first_slot_global_index + s;
                slot.extruder_name = specs[pos].extruder;
                unit.slots.push_back(slot);
            }
            info.units.push_back(unit);
        }
        if (system_type)
            info.type = *system_type;
        info.total_slots = first_slot;
        info.current_slot = loaded_slot;
        info.filament_loaded = loaded_slot >= 0;
        return info;
    }

    int get_current_slot() const override {
        return loaded_slot;
    }

    SlotInfo get_slot_info(int global_index) const override {
        SlotInfo slot = AmsBackendMock::get_slot_info(global_index);
        if (global_index == moving_slot)
            slot.motion = LaneMotion::TowardHub;
        return slot;
    }

    DryerInfo get_dryer_info(int unit = 0) const override {
        DryerInfo d;
        d.supported = true;
        d.active = (unit == drying_unit);
        d.remaining_min = 90;
        return d;
    }

    std::vector<UnitSpec> specs;
    std::optional<AmsType> system_type; ///< set to a type with baked unit art
    /// The first unit's own number. 0 numbers units by position, which is what the
    /// overview's per-unit environment subjects are keyed on.
    int own_number_base = kOwnNumberBase;
    mutable int info_reads = 0;              ///< get_system_info() calls, a full copy each
    int loaded_slot = 2 * kSlotsPerUnit + 1; ///< a bay of unit 2
    int drying_unit = kOwnNumberBase + 6;    ///< by the unit's own number
    [[nodiscard]] int get_bowden_progress() const override {
        return bowden_progress;
    }
    [[nodiscard]] AmsAction get_current_action() const override {
        return action ? *action : AmsBackendMock::get_current_action();
    }
    int bowden_progress = -1;        ///< IGateSelector's bowden progress
    std::optional<AmsAction> action; ///< the action reported, unset for the mock's own
    int moving_slot = -1;            ///< the bay the unit moves on its own, -1 none
};

class PagingFixture : public LVGLUITestFixture {
  public:
    auto cards() {
        return AmsPanelTestAccess::unit_cards(panel());
    }
    auto card_units() {
        return AmsPanelTestAccess::unit_card_units(panel());
    }
    bool in_unit_view() {
        return AmsPanelTestAccess::in_unit_view(panel());
    }

    PagingFixture() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);
        helix::ui::destroy_static_panels();

        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = lv_obj_create(test_screen());
        panels[static_cast<int>(PanelId::Controls)] = lv_obj_create(test_screen());
        NavigationManager::instance().set_panels(panels);
        UITest::init(test_screen());
        install();
    }

    ~PagingFixture() override {
        UITest::cleanup();
        helix::ui::destroy_static_panels();
        drain();
        AmsState::instance().set_backend(nullptr);
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    /// A fresh fleet; @p tweak edits it before the first sync.
    template <typename F> PagedFleet* install(F&& tweak) {
        auto mock = std::make_unique<PagedFleet>();
        tweak(*mock);
        REQUIRE(mock->start().success());
        auto* raw = mock.get();
        AmsState::instance().set_backend(std::move(mock));
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();
        return raw;
    }
    PagedFleet* install() {
        return install([](PagedFleet&) {});
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }

    /// A drain, then the callbacks that drain deferred (a unit-view sync waits one tick).
    static void settle() {
        drain();
        drain();
    }

    /// Open the panel: the overview.
    void open() {
        navigate_to_ams_panel();
        drain();
        process_lvgl(80);
    }

    /// Tap the unit card of the unit at @p unit_pos in AmsSystemInfo::units.
    void enter(int unit_pos) {
        const auto tiles = cards();
        const auto units = card_units();
        for (size_t i = 0; i < tiles.size(); ++i) {
            if (units[i] == unit_pos) {
                tap(tiles[i]);
                return;
            }
        }
        FAIL("no unit card for unit " << unit_pos);
    }

    /// Open the panel and zoom into the unit at @p unit_pos.
    void open_at(int unit_pos) {
        open();
        REQUIRE_FALSE(in_unit_view());
        enter(unit_pos);
        REQUIRE(in_unit_view());
    }

    void close() {
        NavigationManager::instance().go_back();
        drain();
        process_lvgl(50);
    }

    AmsOverviewPanel& panel() {
        auto* p = helix::lazy_global_if_exists<AmsOverviewPanel>();
        REQUIRE(p != nullptr);
        return *p;
    }

    lv_obj_t* root() {
        return panel().get_panel();
    }

    lv_obj_t* named(const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(root(), name);
        REQUIRE(obj != nullptr);
        return obj;
    }

    static int subject(lv_subject_t* s) {
        return lv_subject_get_int(s);
    }
    static int page_count() {
        return subject(AmsState::instance().get_ams_page_count_subject());
    }
    static int page_current() {
        return subject(AmsState::instance().get_ams_page_current_subject());
    }
    static std::string unit_name() {
        return lv_subject_get_string(AmsState::instance().get_ams_page_unit_name_subject());
    }

    /// The unit view's env chip; the overview's cards carry chips of the same name.
    lv_obj_t* view_chip() {
        lv_obj_t* chip = lv_obj_find_by_name(named("unit_detail_container"), "env_indicator");
        REQUIRE(chip != nullptr);
        return chip;
    }

    bool hidden(const char* name) {
        return lv_obj_is_hidden(named(name));
    }

    void tap(lv_obj_t* obj) {
        lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
        drain();
        process_lvgl(30);
    }

    /// Step to @p page by the next/previous arrows.
    void go_to(int page) {
        for (int guard = 0; page_current() < page && guard < 200; ++guard)
            tap(named("page_next_button"));
        for (int guard = 0; page_current() > page && guard < 200; ++guard)
            tap(named("page_prev_button"));
        REQUIRE(page_current() == page);
    }

    /// A point inside the left column that is neither an arrow nor a spool.
    lv_point_t empty_spot() {
        lv_area_t c;
        lv_obj_get_coords(named("detail_path_container"), &c);
        return {(c.x1 + c.x2) / 2 + 20, (c.y1 + c.y2) / 2 + 40};
    }

    /// One swipe: down at @p from, one jump of @p dx pixels, up.
    void swipe(lv_point_t from, int32_t dx) {
        REQUIRE(UITest::press_at(from.x, from.y));
        REQUIRE(UITest::move_to(from.x + dx, from.y));
        REQUIRE(UITest::release());
        drain();
        process_lvgl(50);
    }

    /// Whether a slot context menu is on screen.
    bool slot_menu_open() {
        lv_obj_t* backdrop = lv_obj_find_by_name(test_screen(), "context_backdrop");
        return backdrop != nullptr && !lv_obj_is_hidden(backdrop);
    }

    /// The canvas's hub box.
    lv_area_t hub_box() {
        lv_area_t box;
        REQUIRE(ui_filament_path_canvas_get_hub_box(named("detail_path_canvas"), &box));
        return box;
    }

    bool animations_were_enabled_ = true;
};

} // namespace helix::test::paging
