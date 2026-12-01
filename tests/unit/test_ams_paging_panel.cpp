// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_paging_panel.cpp
 * @brief The overview's unit view: one unit per page, stepped, swiped and kept on its unit.
 *
 * Drives the real AmsOverviewPanel against a twelve-unit fleet shaped like the OpenAMS
 * mock: units 0-9 on hub "fps", units 10-11 on hub "fps2". Unit 2 holds the loaded slot
 * and unit 6 is drying. The panel opens on its overview; tapping a unit card zooms into the
 * unit view, open on that unit's page.
 */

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
#include "../test_helpers/ams_panel_test_access.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/scoped_geometry.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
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

using namespace helix;
using helix::ui::fpath::get_data;

namespace {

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

int subject_value(lv_subject_t* subject) {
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
    int moving_slot = -1;                    ///< the bay the unit moves on its own, -1 none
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

} // namespace

TEST_CASE_METHOD(PagingFixture, "Unit view: the panel opens on the overview",
                 "[ams][pages][panel][overview]") {
    open();
    REQUIRE(helix::nav::is_showing(root()));

    CHECK_FALSE(AmsPanelTestAccess::in_unit_view(panel()));
    CHECK(subject(AmsState::instance().get_ams_unit_view_active_subject()) == 0);
    CHECK(page_count() == 0);
    CHECK(AmsPanelTestAccess::unit_cards(panel()).size() == 12);
    CHECK_FALSE(lv_obj_is_hidden(named("unit_cards_row")));

    // Each card's drop binds its own unit's humidity subject, not unit 0's.
    const auto cards = AmsPanelTestAccess::unit_cards(panel());
    const auto units = AmsPanelTestAccess::unit_card_units(panel());
    REQUIRE(cards.size() == units.size());
    for (size_t i = 0; i < cards.size(); ++i) {
        if (units[i] >= AmsState::kMaxUnits)
            continue; // past the cap a card binds the always-off placeholders
        lv_subject_set_int(AmsState::instance().get_env_ind_humidity_subject(units[i]),
                           (30 + units[i]) * 10);
    }
    for (size_t i = 0; i < cards.size(); ++i) {
        if (units[i] >= AmsState::kMaxUnits)
            continue;
        lv_obj_t* drop = lv_obj_find_by_name(cards[i], "env_humidity_drop");
        REQUIRE(drop != nullptr);
        CHECK(helix::ui::humidity_drop_value(drop) == (30 + units[i]) * 10);
    }
    CHECK_FALSE(lv_obj_is_hidden(named("system_path_area")));
    CHECK(lv_obj_is_hidden(named("unit_detail_container")));
    CHECK_FALSE(lv_obj_is_hidden(named("header_title")));
    CHECK(lv_obj_is_hidden(named("header_backend_suffix")));
}

TEST_CASE_METHOD(PagingFixture, "Unit view: tapping a card opens that unit's page",
                 "[ams][pages][panel][overview]") {
    // The cards run in nozzle order, so units feeding one extruder sit together there, unlike
    // the backend's order; the pages follow the cards.
    install([](PagedFleet& f) {
        f.specs = {{"unit_0", "", false, kSlotsPerUnit, true, "e0"},
                   {"unit_1", "", false, kSlotsPerUnit, true, "e1"},
                   {"unit_2", "", false, kSlotsPerUnit, true, "e0"},
                   {"unit_3", "", false, kSlotsPerUnit, true, "e1"}};
        f.loaded_slot = -1;
    });
    open();
    const auto card_units = AmsPanelTestAccess::unit_card_units(panel());
    REQUIRE(card_units.size() == 4);

    // The page each unit has once the view is open.
    std::vector<int> page_of(4, -1);
    for (int unit = 0; unit < 4; ++unit) {
        enter(unit);
        REQUIRE(AmsPanelTestAccess::in_unit_view(panel()));
        page_of[unit] = page_current();
        tap(named("back_button"));
        REQUIRE_FALSE(AmsPanelTestAccess::in_unit_view(panel()));
    }
    // The cards are not in the backend's order, and each unit's page is its card's position.
    REQUIRE(card_units != std::vector<int>({0, 1, 2, 3}));
    for (size_t card = 0; card < card_units.size(); ++card)
        CHECK(page_of[card_units[card]] == static_cast<int>(card));

    // Each card opens its own unit, whichever card position and page that is.
    const auto cards = AmsPanelTestAccess::unit_cards(panel());
    for (size_t card = 0; card < cards.size(); ++card) {
        CAPTURE(card);
        const int unit = card_units[card];
        tap(cards[card]);
        REQUIRE(AmsPanelTestAccess::in_unit_view(panel()));
        CHECK(page_current() == page_of[unit]);
        CHECK(AmsPanelTestAccess::shown_unit_position(panel()) == unit);
        CHECK(unit_name() == "Box unit " + std::to_string(unit));
        tap(named("back_button"));
    }
}

TEST_CASE_METHOD(PagingFixture, "Unit view: a card of the fleet opens its own page",
                 "[ams][pages][panel][overview]") {
    open_at(2);
    CHECK(page_count() == 12);
    CHECK(page_current() == 2);
    CHECK(unit_name() == "Box unit 2");
    CHECK(AmsPanelTestAccess::shown_unit_position(panel()) == 2);
    CHECK(subject(AmsState::instance().get_ams_unit_view_active_subject()) == 1);

    // The overview's elements give way to the unit view, and the header names the unit.
    CHECK(lv_obj_is_hidden(named("unit_cards_row")));
    CHECK(lv_obj_is_hidden(named("system_path_area")));
    CHECK_FALSE(lv_obj_is_hidden(named("unit_detail_container")));
    CHECK(lv_obj_is_hidden(named("header_title")));
    CHECK_FALSE(lv_obj_is_hidden(named("header_backend_suffix")));

    SECTION("another card opens its page") {
        tap(named("back_button"));
        enter(10);
        CHECK(page_current() == 10);
        CHECK(unit_name() == "Box unit 10");
    }
}

TEST_CASE_METHOD(PagingFixture, "Unit view: the arrows step one page and stop at the ends",
                 "[ams][pages][panel]") {
    open_at(2);
    REQUIRE(page_current() == 2);

    tap(named("page_next_button"));
    CHECK(page_current() == 3);
    CHECK(unit_name() == "Box unit 3");
    tap(named("page_next_button"));
    CHECK(page_current() == 4);
    tap(named("page_prev_button"));
    CHECK(page_current() == 3);

    SECTION("the first page has no previous arrow, and the last no next arrow") {
        go_to(0);
        CHECK(subject(AmsState::instance().get_ams_page_has_prev_subject()) == 0);
        CHECK(subject(AmsState::instance().get_ams_page_has_next_subject()) == 1);
        CHECK(hidden("page_prev_button"));
        CHECK_FALSE(hidden("page_next_button"));
        // A step that is not available changes nothing.
        CHECK_FALSE(panel().prev_page());
        CHECK(page_current() == 0);

        go_to(11);
        CHECK(subject(AmsState::instance().get_ams_page_has_prev_subject()) == 1);
        CHECK(subject(AmsState::instance().get_ams_page_has_next_subject()) == 0);
        CHECK_FALSE(hidden("page_prev_button"));
        CHECK(hidden("page_next_button"));
        CHECK_FALSE(panel().next_page());
        CHECK(page_current() == 11);
    }

    SECTION("a middle page has both") {
        CHECK_FALSE(hidden("page_prev_button"));
        CHECK_FALSE(hidden("page_next_button"));
    }
}

TEST_CASE_METHOD(PagingFixture, "Unit view: one page shows no arrows and no dots",
                 "[ams][pages][panel]") {
    install([](PagedFleet& f) {
        f.specs.resize(2);
        f.specs[1].absent = true;
        f.loaded_slot = 1;
    });
    open_at(0);

    CHECK(page_count() == 1);
    CHECK(page_current() == 0);
    CHECK(subject(AmsState::instance().get_ams_page_has_prev_subject()) == 0);
    CHECK(subject(AmsState::instance().get_ams_page_has_next_subject()) == 0);
    CHECK(hidden("page_prev_button"));
    CHECK(hidden("page_next_button"));
    CHECK(hidden("page_dots"));
}

TEST_CASE_METHOD(PagingFixture, "Unit view: the arrows are 48 px touch targets",
                 "[ams][pages][panel]") {
    open_at(2);
    lv_obj_update_layout(root());
    for (const char* name : {"page_prev_button", "page_next_button"}) {
        CAPTURE(name);
        CHECK(lv_obj_get_width(named(name)) >= 48);
        CHECK(lv_obj_get_height(named(name)) >= 48);
    }

    // Level with the hub box, at the left and right edges of the path area.
    const lv_area_t hub = hub_box();
    lv_area_t prev;
    lv_area_t next;
    lv_area_t path;
    lv_obj_get_coords(named("page_prev_button"), &prev);
    lv_obj_get_coords(named("page_next_button"), &next);
    lv_obj_get_coords(named("detail_path_container"), &path);
    const int32_t hub_mid = (hub.y1 + hub.y2) / 2;
    CHECK(std::abs((prev.y1 + prev.y2) / 2 - hub_mid) <= 1);
    CHECK(std::abs((next.y1 + next.y2) / 2 - hub_mid) <= 1);
    CHECK(prev.x1 == path.x1);
    CHECK(next.x2 == path.x2);
    CHECK(prev.x2 < hub.x1);
    CHECK(next.x1 > hub.x2);
}

TEST_CASE_METHOD(PagingFixture, "Unit view: one dot per page, the current one in the accent",
                 "[ams][pages][panel]") {
    open_at(2);
    lv_obj_t* dots = named("page_dots");
    REQUIRE(lv_obj_get_child_count(dots) == 12);

    const lv_color_t accent = theme_manager_get_color("primary");
    const lv_color_t idle = theme_manager_get_color("text");
    auto dot_color = [&](uint32_t i) {
        return lv_obj_get_style_bg_color(lv_obj_get_child(dots, i), LV_PART_MAIN);
    };

    for (uint32_t i = 0; i < 12; ++i) {
        CAPTURE(i);
        CHECK(lv_color_eq(dot_color(i), i == 2 ? accent : idle));
        // Every dot the same size.
        CHECK(lv_obj_get_width(lv_obj_get_child(dots, i)) ==
              lv_obj_get_width(lv_obj_get_child(dots, 0)));
    }

    tap(named("page_next_button"));
    for (uint32_t i = 0; i < 12; ++i) {
        CAPTURE(i);
        CHECK(lv_color_eq(dot_color(i), i == 3 ? accent : idle));
    }
}

TEST_CASE_METHOD(PagingFixture, "Unit view: the dot pitch closes to a floor, then the row scrolls",
                 "[ams][pages][panel]") {
    open_at(2);
    lv_obj_t* dots = named("page_dots");
    lv_obj_update_layout(root());
    const int32_t nominal = theme_manager_get_spacing("space_sm");
    const int32_t floor_gap = theme_manager_get_spacing("space_xxs");
    const int32_t dot = theme_manager_get_spacing("ams_page_dot_size");
    const int32_t avail = lv_obj_get_content_width(dots);

    // Twelve dots fit at the nominal pitch here.
    REQUIRE(12 * dot + 11 * nominal <= avail);
    CHECK(lv_obj_get_style_pad_column(dots, LV_PART_MAIN) == nominal);

    // Enough units to need less than the nominal gap, then more than the floor allows.
    const int closing = (avail - 2 * dot) / (dot + nominal) + 3;
    REQUIRE(closing * dot + (closing - 1) * floor_gap <= avail);
    install([&](PagedFleet& f) {
        f.specs.clear();
        for (int u = 0; u < closing; ++u)
            f.specs.push_back({"unit_" + std::to_string(u), "", false});
        f.loaded_slot = -1;
    });
    close();
    open_at(0);
    REQUIRE(page_count() == closing);
    process_lvgl(60);
    const int32_t gap = lv_obj_get_style_pad_column(dots, LV_PART_MAIN);
    CHECK(gap < nominal);
    CHECK(gap >= floor_gap);
    CHECK(lv_obj_get_scroll_right(dots) <= 0);

    const int past = avail / (dot + floor_gap) + 6;
    install([&](PagedFleet& f) {
        f.specs.clear();
        for (int u = 0; u < past; ++u)
            f.specs.push_back({"unit_" + std::to_string(u), "", false});
        f.loaded_slot = -1;
    });
    close();
    open_at(0);
    REQUIRE(page_count() == past);
    process_lvgl(60);
    CHECK(lv_obj_get_style_pad_column(dots, LV_PART_MAIN) == floor_gap);
    // The row overflows, and the last page's dot is brought into view when it is current.
    CHECK(lv_obj_get_scroll_right(dots) > 0);
    go_to(past - 1);
    process_lvgl(60);
    lv_area_t row;
    lv_area_t last_dot;
    lv_obj_get_coords(dots, &row);
    lv_obj_get_coords(lv_obj_get_child(dots, past - 1), &last_dot);
    CHECK(last_dot.x2 <= row.x2);
}

TEST_CASE_METHOD(PagingFixture, "Unit view: a horizontal swipe pages, left for next",
                 "[ams][pages][panel][swipe]") {
    open_at(2);
    REQUIRE(page_current() == 2);
    const lv_point_t spot = empty_spot();

    swipe(spot, -150);
    CHECK(page_current() == 3);
    swipe(spot, +150);
    CHECK(page_current() == 2);
    swipe(spot, +150);
    CHECK(page_current() == 1);

    SECTION("a vertical drag pages nowhere") {
        REQUIRE(UITest::press_at(spot.x, spot.y));
        REQUIRE(UITest::move_to(spot.x, spot.y + 120));
        REQUIRE(UITest::release());
        drain();
        CHECK(page_current() == 1);
    }

    SECTION("a swipe toward a hidden arrow is ignored") {
        go_to(0);
        swipe(spot, +150);
        CHECK(page_current() == 0);
        go_to(11);
        swipe(spot, -150);
        CHECK(page_current() == 11);
    }
}

TEST_CASE_METHOD(PagingFixture, "Unit view: a swipe that starts on a spool is not a tap on it",
                 "[ams][pages][panel][swipe]") {
    open_at(2);
    auto spool_center = [&] {
        lv_obj_t* slot = lv_obj_get_child(named("slot_grid"), 0);
        REQUIRE(slot != nullptr);
        lv_area_t c;
        lv_obj_get_coords(slot, &c);
        return lv_point_t{(c.x1 + c.x2) / 2, (c.y1 + c.y2) / 2};
    };

    // A tap there opens the slot menu: the known positive for the checks below.
    lv_point_t on_spool = spool_center();
    REQUIRE(UITest::press_at(on_spool.x, on_spool.y));
    REQUIRE(UITest::release());
    drain();
    process_lvgl(60);
    REQUIRE(slot_menu_open());
    close();
    open_at(2);
    REQUIRE_FALSE(slot_menu_open());

    SECTION("a swipe that pages") {
        const int before = page_current();
        swipe(on_spool, -150);
        process_lvgl(60);
        CHECK(page_current() == before + 1);
        CHECK_FALSE(slot_menu_open());
    }

    SECTION("a swipe that goes nowhere still does not tap the spool it began on") {
        // The page does not change, so the spool it began on is still under the finger
        // when it lifts: the release must not count as a tap.
        go_to(11);
        on_spool = spool_center();
        swipe(on_spool, -150);
        process_lvgl(60);
        CHECK(page_current() == 11);
        CHECK_FALSE(slot_menu_open());
    }
}

TEST_CASE_METHOD(PagingFixture, "Unit view: the hub stays put from page to page of a hub",
                 "[ams][pages][panel]") {
    open_at(2);
    go_to(0);
    const lv_area_t first = hub_box();
    go_to(5);
    const lv_area_t middle = hub_box();
    go_to(9);
    const lv_area_t last = hub_box();

    // The stubs' entries widen the hub the same on every page, so the box does not move.
    CHECK(lv_area_get_width(&first) == lv_area_get_width(&middle));
    CHECK(lv_area_get_width(&middle) == lv_area_get_width(&last));
    CHECK(first.x1 == middle.x1);
    CHECK(middle.x1 == last.x1);
    CHECK(first.y1 == middle.y1);
    CHECK(middle.y1 == last.y1);
}

TEST_CASE_METHOD(PagingFixture, "Unit view: a tap on an off-page chip pages to its side",
                 "[ams][pages][panel][offpage]") {
    open_at(2);
    const int start = page_current();
    lv_obj_t* canvas = named("detail_path_canvas");
    auto tap_chip = [&](int side) {
        lv_obj_invalidate(canvas);
        process_lvgl(30);
        const auto* data = get_data(canvas);
        REQUIRE(data != nullptr);
        REQUIRE(data->hits.offpage_valid[side]);
        const lv_area_t& chip = data->hits.offpage[side];
        REQUIRE(UITest::click_at((chip.x1 + chip.x2) / 2, (chip.y1 + chip.y2) / 2));
        settle();
        process_lvgl(30);
    };
    tap_chip(1);
    CHECK(page_current() == start + 1);
    tap_chip(0);
    CHECK(page_current() == start);
}

TEST_CASE_METHOD(PagingFixture, "Unit view: the canvas is told the units on other pages",
                 "[ams][pages][panel][stubs]") {
    open_at(2);
    lv_obj_t* canvas = named("detail_path_canvas");
    const auto* data = get_data(canvas);
    REQUIRE(data != nullptr);

    // Unit 2: units 0 and 1 before it, 3-9 after it, and unit 6 among them is drying.
    CHECK(data->offpage_before == 2);
    CHECK(data->offpage_after == 7);
    CHECK_FALSE(data->offpage_before_drying);
    CHECK(data->offpage_after_drying);

    go_to(0);
    CHECK(data->offpage_before == 0);
    CHECK(data->offpage_after == 9);
    go_to(9);
    CHECK(data->offpage_before == 9);
    CHECK(data->offpage_after == 0);
    CHECK(data->offpage_before_drying);
    CHECK_FALSE(data->offpage_after_drying);

    // The second hub is its own group: nothing on the first hub's side.
    go_to(10);
    CHECK(data->offpage_before == 0);
    CHECK(data->offpage_after == 1);
    go_to(11);
    CHECK(data->offpage_before == 1);
    CHECK(data->offpage_after == 0);

    SECTION("a dryer starting elsewhere reaches the stubs") {
        go_to(2);
        auto* fleet = static_cast<PagedFleet*>(AmsState::instance().get_backend());
        fleet->drying_unit = kOwnNumberBase + 1;
        AmsState::instance().sync_from_backend();
        settle();
        CHECK(data->offpage_before_drying);
        CHECK_FALSE(data->offpage_after_drying);
        CHECK(page_current() == 2);
    }
}

TEST_CASE_METHOD(PagingFixture, "Unit view: the path streams a lane the unit moves on its own",
                 "[ams][pages][panel][overview][ace_motion]") {
    PagedFleet* fleet = install([](PagedFleet& f) { f.loaded_slot = -1; });
    open_at(0);
    const auto* d = helix::ui::fpath::get_data(named("detail_path_canvas"));
    REQUIRE(d);
    REQUIRE(d->anim.lane_motion_slot == -1);

    // Only the motion changes: no slot, version or action subject moves with it.
    fleet->moving_slot = 1;
    lv_subject_set_int(AmsState::instance().get_path_lane_motion_subject(),
                       1 * 3 + static_cast<int>(LaneMotion::TowardHub));
    settle();
    CHECK(d->anim.lane_motion_slot == 1);
}

TEST_CASE_METHOD(PagingFixture, "Unit view: the env chip shows the unit on screen",
                 "[ams][pages][panel][env]") {
    install([](PagedFleet& f) { f.loaded_slot = 10 * kSlotsPerUnit + 1; });
    open_at(10);
    REQUIRE(page_current() == 10);

    lv_subject_t* temp = lv_xml_get_subject(nullptr, "ams_env_ind_detail_temp_text");
    REQUIRE(temp != nullptr);
    CHECK(std::string(lv_subject_get_string(temp)) == "30\xC2\xB0"
                                                      "C");
    lv_subject_t* humidity = lv_xml_get_subject(nullptr, "ams_env_ind_detail_humidity_text");
    REQUIRE(humidity != nullptr);
    CHECK(std::string(lv_subject_get_string(humidity)) == "40%");
    lv_obj_t* drop = lv_obj_find_by_name(view_chip(), "env_humidity_drop");
    REQUIRE(drop != nullptr);
    CHECK(helix::ui::humidity_drop_value(drop) == 400);
    // Tapping the chip opens the environment of this unit.
    CHECK(reinterpret_cast<intptr_t>(lv_obj_get_user_data(view_chip())) == kOwnNumberBase + 10);

    go_to(0);
    CHECK(std::string(lv_subject_get_string(temp)) == "20\xC2\xB0"
                                                      "C");
    CHECK(reinterpret_cast<intptr_t>(lv_obj_get_user_data(view_chip())) == kOwnNumberBase);
}

TEST_CASE_METHOD(PagingFixture, "Unit view: a disconnected unit's page says so in the header",
                 "[ams][pages][panel]") {
    install([](PagedFleet& f) { f.specs[3].connected = false; });
    open_at(2);
    REQUIRE(page_current() == 2);
    lv_obj_t* chip = named("detail_disconnected_chip");
    CHECK(lv_obj_is_hidden(chip));

    // The flag is the viewed unit's, and it follows the page.
    go_to(3);
    CHECK_FALSE(lv_obj_is_hidden(chip));
    go_to(4);
    CHECK(lv_obj_is_hidden(chip));
}

TEST_CASE_METHOD(PagingFixture, "Unit view: a change in the system keeps the shown unit",
                 "[ams][pages][panel][structure]") {
    open_at(2);
    go_to(4);
    REQUIRE(unit_name() == "Box unit 4");
    auto* fleet = static_cast<PagedFleet*>(AmsState::instance().get_backend());

    SECTION("a unit appearing late does not move the page") {
        fleet->specs.push_back({"unit_new", "fps2", false});
        AmsState::instance().bump_slots_version();
        drain();
        process_lvgl(30);
        CHECK(page_count() == 13);
        CHECK(page_current() == 4);
        CHECK(unit_name() == "Box unit 4");
    }

    SECTION("a unit inserted ahead of the shown one moves its page, not the screen") {
        fleet->specs.insert(fleet->specs.begin(), {"unit_first", "fps", false});
        AmsState::instance().sync_from_backend();
        AmsPanelTestAccess::resync(panel());
        CHECK(page_count() == 13);
        CHECK(page_current() == 5);
        CHECK(unit_name() == "Box unit 4");
    }

    SECTION("the shown unit going absent clamps to a page that remains") {
        fleet->specs[4].absent = true;
        AmsState::instance().sync_from_backend();
        AmsPanelTestAccess::resync(panel());
        CHECK(page_count() == 11);
        CHECK(page_current() == 4);
        CHECK(unit_name() != "Box unit 4");
        CHECK(AmsPanelTestAccess::shown_unit_position(panel()) == 5);
    }

    SECTION("the last unit going absent while shown clamps to the new last page") {
        go_to(11);
        fleet->specs[11].absent = true;
        AmsState::instance().sync_from_backend();
        AmsPanelTestAccess::resync(panel());
        CHECK(page_count() == 11);
        CHECK(page_current() == 10);
        CHECK(unit_name() == "Box unit 10");
    }

    SECTION("a refresh that changes nothing leaves the page alone") {
        fleet->loaded_slot = 9 * kSlotsPerUnit;
        AmsState::instance().sync_from_backend();
        drain();
        process_lvgl(30);
        // Filament loading elsewhere does not carry the screen along.
        CHECK(page_current() == 4);
        CHECK(unit_name() == "Box unit 4");
    }
}

TEST_CASE_METHOD(PagingFixture, "A panel opened on one unit makes way for the overview",
                 "[ams][pages][panel][overview]") {
    // multiACE reports the SnapSwap first and its ACEs a moment later.
    PagedFleet* fleet = install([](PagedFleet& f) {
        f.specs.resize(1);
        f.own_number_base = 0;
    });
    open();
    AmsPanel* single = get_existing_ams_panel();
    REQUIRE(single != nullptr);
    REQUIRE(helix::nav::is_showing(single->get_panel()));

    fleet->specs.push_back({"unit_1", "fps", false});
    AmsState::instance().sync_from_backend();
    settle();
    process_lvgl(80);
    CHECK(helix::nav::is_showing(root()));
    CHECK_FALSE(helix::nav::is_in_stack(single->get_panel()));
}

TEST_CASE_METHOD(PagingFixture, "Unit view: Back returns to the overview, and Back again leaves",
                 "[ams][pages][panel][overview]") {
    install([](PagedFleet& f) { f.specs[2].connected = false; });
    open_at(2);
    lv_obj_t* panel_root = root();
    REQUIRE(helix::nav::is_showing(panel_root));
    // The unit on screen is the disconnected one.
    REQUIRE(subject(lv_xml_get_subject(nullptr, "ams_viewed_unit_disconnected")) == 1);

    tap(named("back_button"));
    CHECK(helix::nav::is_showing(panel_root));
    CHECK_FALSE(in_unit_view());
    CHECK(subject(AmsState::instance().get_ams_unit_view_active_subject()) == 0);
    CHECK_FALSE(lv_obj_is_hidden(named("unit_cards_row")));
    CHECK_FALSE(lv_obj_is_hidden(named("system_path_area")));
    CHECK(lv_obj_is_hidden(named("unit_detail_container")));
    CHECK_FALSE(lv_obj_is_hidden(named("header_title")));
    CHECK(page_count() == 0);
    CHECK(AmsPanelTestAccess::pages(panel()).empty());
    // No unit is viewed any more.
    CHECK(subject(lv_xml_get_subject(nullptr, "ams_viewed_unit_disconnected")) == 0);

    tap(named("back_button"));
    CHECK_FALSE(helix::nav::is_showing(panel_root));
    CHECK_FALSE(AmsPanelTestAccess::is_open(panel()));
}

TEST_CASE_METHOD(PagingFixture, "Unit view: reopening the panel shows the overview",
                 "[ams][pages][panel][overview]") {
    open_at(2);
    go_to(7);
    close();
    open();
    CHECK(helix::nav::is_showing(root()));
    CHECK_FALSE(in_unit_view());
    CHECK(subject(AmsState::instance().get_ams_unit_view_active_subject()) == 0);
    CHECK_FALSE(lv_obj_is_hidden(named("unit_cards_row")));
    CHECK(lv_obj_is_hidden(named("unit_detail_container")));

    // A card opens its own page again, not the one left behind.
    enter(2);
    CHECK(page_current() == 2);
}

TEST_CASE_METHOD(PagingFixture, "Overview: the canvases keep no chip callback into a cleared panel",
                 "[ams][pages][panel][overview]") {
    open();
    lv_obj_t* area = named("system_path_area");
    lv_obj_t* overview_canvas = nullptr;
    for (uint32_t i = 0; i < lv_obj_get_child_count(area); ++i)
        if (helix::ui::syspath::system_path_data(lv_obj_get_child(area, i)))
            overview_canvas = lv_obj_get_child(area, i);
    REQUIRE(overview_canvas != nullptr);
    lv_obj_t* unit_canvas = named("detail_path_canvas");
    REQUIRE(helix::ui::syspath::system_path_data(overview_canvas)->parked_chip_cb != nullptr);
    REQUIRE(get_data(unit_canvas)->offpage_callback != nullptr);

    // The panel lets go of its widgets before their tree is deleted.
    panel().clear_panel_reference();
    CHECK(helix::ui::syspath::system_path_data(overview_canvas)->parked_chip_cb == nullptr);
    CHECK(get_data(unit_canvas)->offpage_callback == nullptr);
}

TEST_CASE_METHOD(PagingFixture, "Overview: tile height given to the path goes with its card row",
                 "[ams][pages][panel][overview]") {
    open();
    constexpr int32_t kStaleNeed = 17;
    auto path_room = [&] {
        const AmsOverviewPanel& p = panel();
        return std::make_pair(AmsPanelTestAccess::path_extra(p),
                              AmsPanelTestAccess::settled_need(p));
    };

    SECTION("a torn-down panel reopens with full-height tiles") {
        AmsPanelTestAccess::set_path_room(panel(), 40, kStaleNeed);
        helix::ui::destroy_ams_overview_panel_ui();
        CHECK(path_room() == std::make_pair(int32_t{0}, int32_t{INT32_MIN}));
    }
    SECTION("a rebuilt card row fits its path afresh") {
        AmsPanelTestAccess::set_path_room(panel(), 0, kStaleNeed);
        auto* fleet = static_cast<PagedFleet*>(AmsState::instance().get_backend());
        fleet->specs.push_back({"unit_new", "fps2", false});
        AmsState::instance().bump_slots_version();
        drain();
        process_lvgl(30);
        REQUIRE(cards().size() == 13);
        CHECK(path_room().second != kStaleNeed);
    }
}

TEST_CASE_METHOD(PagingFixture, "Unit view: a swipe over the overview pages nothing",
                 "[ams][pages][panel][overview][swipe]") {
    open();
    REQUIRE(lv_obj_get_scroll_right(named("unit_cards_row")) > 0);

    lv_area_t path;
    lv_obj_get_coords(named("system_path_area"), &path);
    const lv_point_t on_path = {(path.x1 + path.x2) / 2, (path.y1 + path.y2) / 2};
    swipe(on_path, -150);
    swipe(on_path, +150);
    CHECK_FALSE(in_unit_view());
    CHECK(page_count() == 0);

    // The cards row still scrolls sideways under a drag, and that pages nothing either.
    lv_obj_t* row = named("unit_cards_row");
    lv_area_t r;
    lv_obj_get_coords(row, &r);
    const lv_point_t on_row = {(r.x1 + r.x2) / 2, (r.y1 + r.y2) / 2};
    const int32_t before = lv_obj_get_scroll_x(row);
    swipe(on_row, -150);
    CHECK(lv_obj_get_scroll_x(row) > before);
    CHECK_FALSE(in_unit_view());
    CHECK(page_count() == 0);
}

TEST_CASE_METHOD(PagingFixture, "Unit view: coming back from an overlay keeps the page",
                 "[ams][pages][panel]") {
    open_at(2);
    go_to(7);
    // An overlay covers the panel and goes away; the panel never closed.
    panel().on_deactivate(DeactivateReason::NavigateAway);
    panel().on_activate();
    CHECK(in_unit_view());
    CHECK(page_current() == 7);
    CHECK(unit_name() == "Box unit 7");
}

TEST_CASE_METHOD(PagingFixture, "Unit view: a single-unit system still opens the AMS panel",
                 "[ams][pages][panel]") {
    auto mock = std::make_unique<AmsBackendMock>(4);
    REQUIRE(mock->start().success());
    AmsState::instance().set_backend(std::move(mock));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();

    open();
    AmsPanel* single = get_existing_ams_panel();
    REQUIRE(single != nullptr);
    CHECK(helix::nav::is_showing(single->get_panel()));
    CHECK(helix::lazy_global_if_exists<AmsOverviewPanel>() == nullptr);
}

TEST_CASE_METHOD(PagingFixture, "Unit view: with no room beside the hub the arrows sit below it",
                 "[ams][pages][panel]") {
    open_at(2);
    lv_obj_t* path = named("detail_path_container");
    lv_area_t wide_hub = hub_box();
    lv_area_t prev;
    lv_obj_get_coords(named("page_prev_button"), &prev);
    // Room beside the hub: level with it.
    CHECK(std::abs((prev.y1 + prev.y2) / 2 - (wide_hub.y1 + wide_hub.y2) / 2) <= 1);
    CHECK(get_data(named("detail_path_canvas"))->edge_reserve > 0);

    // A canvas hardly wider than the hub leaves no room for an arrow at either side.
    const int32_t hub_w = lv_area_get_width(&wide_hub);
    lv_obj_set_width(path, hub_w + 20);
    lv_obj_update_layout(root());
    process_lvgl(50);

    const lv_area_t hub = hub_box();
    lv_obj_get_coords(named("page_prev_button"), &prev);
    lv_area_t next;
    lv_obj_get_coords(named("page_next_button"), &next);
    CHECK(prev.y1 >= hub.y2);
    CHECK(next.y1 >= hub.y2);
    // Still at the canvas edges, and nothing stands in the way of the stubs' labels any more.
    lv_area_t canvas;
    lv_obj_get_coords(named("detail_path_canvas"), &canvas);
    CHECK(prev.x1 == canvas.x1);
    CHECK(next.x2 == canvas.x2);
    CHECK(get_data(named("detail_path_canvas"))->edge_reserve == 0);
}

TEST_CASE_METHOD(PagingFixture,
                 "Unit view: a unit with fewer lanes converges into its own hub on the same line",
                 "[ams][pages][panel]") {
    install([](PagedFleet& f) {
        // A one-bay unit first, then four-bay units, all on one hub.
        f.specs = {{"unit_0", "fps", false, 1},
                   {"unit_1", "fps", false, kSlotsPerUnit},
                   {"unit_2", "fps", false, kSlotsPerUnit}};
        f.loaded_slot = -1;
    });
    open_at(0);

    const lv_area_t first = hub_box();
    go_to(1);
    const lv_area_t second = hub_box();
    // The hub keeps its center line from page to page, under the centered unit.
    CHECK(std::abs((first.x1 + first.x2) / 2 - (second.x1 + second.x2) / 2) <= 1);
    // The four-bay unit's hub is its own, never narrower than the one-bay unit's: both hold at
    // least the box's label.
    CHECK(lv_area_get_width(&second) >= lv_area_get_width(&first));
}

TEST_CASE_METHOD(PagingFixture,
                 "Unit view: the header names the unit, its logo and name on one axis",
                 "[ams][pages][panel]") {
    open_at(2);
    lv_subject_t* bp = lv_xml_get_subject(nullptr, "ui_breakpoint");
    REQUIRE(bp != nullptr);
    const int original = lv_subject_get_int(bp);
    lv_obj_t* logo = named("detail_logo");
    lv_obj_t* name = named("detail_unit_name");

    for (int breakpoint = 0; breakpoint <= 4; breakpoint++) {
        CAPTURE(breakpoint);
        lv_subject_set_int(bp, breakpoint);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
        lv_obj_update_layout(lv_obj_get_screen(logo));
        CHECK_FALSE(lv_obj_is_hidden(logo));
        CHECK_FALSE(lv_obj_is_hidden(name));
        lv_area_t logo_box;
        lv_area_t name_box;
        lv_obj_get_coords(logo, &logo_box);
        lv_obj_get_coords(name, &name_box);
        CHECK(std::abs((logo_box.y1 + logo_box.y2) - (name_box.y1 + name_box.y2)) <= 2);
        CHECK_FALSE(lv_obj_is_hidden(named("header_backend_suffix")));
        // The overview's own title is not in play.
        CHECK(lv_obj_is_hidden(named("header_title")));
    }
    lv_subject_set_int(bp, original);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLTestFixture, "AmsState: the page subjects hold a page inside its count",
                 "[ams][pages][subjects]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(true);

    auto values = [&] {
        return std::array<int, 4>{subject_value(ams.get_ams_page_count_subject()),
                                  subject_value(ams.get_ams_page_current_subject()),
                                  subject_value(ams.get_ams_page_has_prev_subject()),
                                  subject_value(ams.get_ams_page_has_next_subject())};
    };

    ams.set_unit_page(5, 2);
    CHECK(values() == std::array<int, 4>{5, 2, 1, 1});
    ams.set_unit_page(5, 0);
    CHECK(values() == std::array<int, 4>{5, 0, 0, 1});
    ams.set_unit_page(5, 4);
    CHECK(values() == std::array<int, 4>{5, 4, 1, 0});
    // A page outside the count lands on the nearest one.
    ams.set_unit_page(5, 9);
    CHECK(values() == std::array<int, 4>{5, 4, 1, 0});
    ams.set_unit_page(5, -3);
    CHECK(values() == std::array<int, 4>{5, 0, 0, 1});
    // One page, or none: no neighbor either way.
    ams.set_unit_page(1, 0);
    CHECK(values() == std::array<int, 4>{1, 0, 0, 0});
    ams.set_unit_page(0, 3);
    CHECK(values() == std::array<int, 4>{0, 0, 0, 0});

    ams.set_unit_page_header("Box 7", nullptr);
    CHECK(std::string(lv_subject_get_string(ams.get_ams_page_unit_name_subject())) == "Box 7");
    ams.set_unit_page(0, 0);
    ams.set_unit_page_header("", nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "AmsState: the header's has-logo flag follows the logo path",
                 "[ams][pages][subjects][logo]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    auto has_logo = [&] { return subject_value(ams.get_ams_page_has_logo_subject()); };

    ams.set_unit_page_header("Box 7", "A:/logo.png");
    CHECK(has_logo() == 1);
    // A unit without a logo clears the flag, so XML hides the image instead of leaving a gap.
    ams.set_unit_page_header("Box 7", nullptr);
    CHECK(has_logo() == 0);
    ams.set_unit_page_header("Box 7", "A:/logo.png");
    CHECK(has_logo() == 1);
    ams.set_unit_page_header("Box 7", "");
    CHECK(has_logo() == 0);
    ams.set_unit_page_header("", nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "AmsState: the header's logo-color flag follows the shown unit",
                 "[ams][pages][subjects][logo]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    auto is_color = [&] { return subject_value(ams.get_ams_page_unit_logo_color_subject()); };

    ams.set_unit_page_header("OpenAMS 1", "A:/openams.png", true);
    CHECK(is_color() == 1);
    // The next unit's mono mark is tinted again.
    ams.set_unit_page_header("Box 7", "A:/mono.png", false);
    CHECK(is_color() == 0);
    ams.set_unit_page_header("OpenAMS 1", "A:/openams.png", true);
    ams.set_unit_page_header("", nullptr);
    CHECK(is_color() == 0);
}

// The widget's captions are XML components, so the fixture registers them.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Bypass spool follows AmsState: hidden with the node, painted with the spool",
                 "[ams][bypass][spool_widget]") {
    class BypassMock : public AmsBackendMock {
      public:
        BypassMock() : AmsBackendMock(4) {}
        AmsSystemInfo get_system_info() const override {
            AmsSystemInfo info = AmsBackendMock::get_system_info();
            info.supports_bypass = true;
            return info;
        }
    };

    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    auto mock = std::make_unique<BypassMock>();
    REQUIRE(mock->start().success());
    ams.set_backend(std::move(mock));
    ams.sync_from_backend();

    helix::ui::BypassSpoolWidgets w =
        helix::ui::bypass_spool_create(lv_screen_active(), nullptr, nullptr);
    REQUIRE(w.valid());

    SlotInfo spool;
    spool.color_rgb = 0x3366CC;
    spool.material = "PETG";
    helix::AmsStateTestAccess::seed_external_spool(spool);
    helix::ui::bypass_spool_sync_from_state(w);
    REQUIRE(helix::ui::bypass_node_visible_for(ams.get_backend()));
    CHECK_FALSE(lv_obj_is_hidden(w.box));
    CHECK(w.cached_color_rgb == 0x3366CC);
    CHECK(w.cached_has_spool);
    CHECK(std::string(w.cached_material) == "PETG");

    // The node leaves the path: the widget goes with it.
    ams.set_backend(nullptr);
    helix::ui::bypass_spool_sync_from_state(w);
    CHECK(lv_obj_is_hidden(w.box));

    helix::ui::bypass_spool_destroy(w);
}

TEST_CASE_METHOD(PagingFixture, "Unit view: subjects that fire in one tick sync the pages once",
                 "[ams][pages][panel]") {
    open_at(2);
    auto& ams = AmsState::instance();
    auto bump = [](lv_subject_t* subject) {
        lv_subject_set_int(subject, lv_subject_get_int(subject) + 1);
    };
    settle();
    const int base = AmsPanelTestAccess::pages_refreshes(panel());

    SECTION("a dryer change and the slots bump that rides with it") {
        bump(ams.get_units_dryer_version_subject());
        bump(ams.get_slots_version_subject());
        // Nothing runs inside the observers: the sync waits for the tick.
        CHECK(AmsPanelTestAccess::pages_refreshes(panel()) == base);
        settle();
        CHECK(AmsPanelTestAccess::pages_refreshes(panel()) == base + 1);
    }

    SECTION("the active slot moving as well") {
        bump(ams.get_units_dryer_version_subject());
        bump(ams.get_slots_version_subject());
        lv_subject_set_int(ams.get_current_slot_subject(),
                           lv_subject_get_int(ams.get_current_slot_subject()) == 0 ? 1 : 0);
        settle();
        CHECK(AmsPanelTestAccess::pages_refreshes(panel()) == base + 1);
    }

    SECTION("a sync reads the system info once") {
        auto* fleet = static_cast<PagedFleet*>(ams.get_backend());
        ams.bump_slots_version();
        const int reads = fleet->info_reads;
        AmsPanelTestAccess::resync(panel());
        CHECK(fleet->info_reads == reads + 1);
    }

    SECTION("a backend change reaching the open unit view costs one read") {
        // AmsState's sync and every observer it wakes share one reading
        // (prestonbrown/helixscreen#1777).
        auto* fleet = static_cast<PagedFleet*>(ams.get_backend());
        fleet->loaded_slot = 3 * kSlotsPerUnit;
        const int version = lv_subject_get_int(ams.get_slots_version_subject());
        const int reads = fleet->info_reads;
        ams.sync_from_backend();
        settle();
        REQUIRE(lv_subject_get_int(ams.get_slots_version_subject()) != version);
        REQUIRE(AmsPanelTestAccess::pages_refreshes(panel()) == base + 1);
        CHECK(fleet->info_reads == reads + 1);
    }

    SECTION("a later tick syncs again") {
        bump(ams.get_slots_version_subject());
        settle();
        bump(ams.get_slots_version_subject());
        settle();
        CHECK(AmsPanelTestAccess::pages_refreshes(panel()) == base + 2);
    }
}

TEST_CASE_METHOD(PagingFixture, "Unit view: refresh cost bench", "[.][bench][ams][pages]") {
    open_at(2);
    auto& ams = AmsState::instance();
    constexpr int kRuns = 1000;
    using Clock = std::chrono::steady_clock;
    auto bump = [](lv_subject_t* s) { lv_subject_set_int(s, lv_subject_get_int(s) + 1); };

    for (int i = 0; i < 50; ++i) {
        ams.bump_slots_version();
        settle();
    }
    auto* fleet = static_cast<PagedFleet*>(ams.get_backend());
    const int reads = fleet->info_reads;
    auto t0 = Clock::now();
    for (int i = 0; i < kRuns; ++i) {
        ams.bump_slots_version();
        settle();
    }
    auto t1 = Clock::now();
    const double reads_per_tick = (fleet->info_reads - reads) / double(kRuns);
    const int before = AmsPanelTestAccess::pages_refreshes(panel());
    for (int i = 0; i < kRuns; ++i) {
        bump(ams.get_units_dryer_version_subject());
        ams.bump_slots_version();
        settle();
    }
    auto t2 = Clock::now();
    const int after = AmsPanelTestAccess::pages_refreshes(panel());
    auto us = [](auto a, auto b) {
        return std::chrono::duration<double, std::micro>(b - a).count() / kRuns;
    };
    WARN("BENCH slots bump: " << us(t0, t1) << " us/tick, backend reads/tick " << reads_per_tick);
    WARN("BENCH dryer+slots bump: " << us(t1, t2) << " us/tick, sync_pages runs/tick "
                                    << (after - before) / double(kRuns));
}

TEST_CASE_METHOD(PagingFixture, "Unit view in portrait: the page dots take a row under the path",
                 "[ams][pages][panel][portrait]") {
    const int size = GENERATE(0, 1);
    const int32_t sizes[][2] = {{272, 480}, {480, 800}};
    helix::test::ScopedGeometry portrait(sizes[size][0], sizes[size][1]);
    lv_subject_t* is_portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(is_portrait != nullptr);
    REQUIRE(lv_subject_get_int(is_portrait) == 1);
    open_at(1);
    lv_obj_update_layout(lv_screen_active());
    lv_obj_t* dots = named("page_dots");
    lv_obj_t* canvas = named("detail_path_canvas");
    REQUIRE_FALSE(lv_obj_is_hidden(dots));
    // A row of the column, so the unit sizer leaves it room under the path...
    CHECK_FALSE(lv_obj_is_floating(dots));
    lv_area_t da, ca, head;
    lv_obj_get_coords(dots, &da);
    lv_obj_get_coords(canvas, &ca);
    CAPTURE(size, da.x1, da.y1, da.x2, da.y2, ca.x1, ca.y1, ca.x2, ca.y2);
    // ...wholly below the path, its toolhead included, and on screen.
    CHECK(da.y1 > ca.y2);
    if (ui_filament_path_canvas_get_toolhead_box(canvas, &head)) {
        CAPTURE(head.y1, head.y2);
        CHECK(da.y1 > head.y2);
    }
    CHECK(da.y2 < sizes[size][1]);
}

// Art tiles on the overview

namespace {

/// The unit art matches an ACE system whose unit reports exactly this many bays.
constexpr int kArtLanes = 4;
constexpr int kNoArtLanes = 6;

void art_fleet(PagedFleet& f, int units) {
    f.system_type = AmsType::ACE;
    f.specs.clear();
    for (int u = 0; u < units; ++u)
        f.specs.push_back({"ACE " + std::to_string(u + 1), "fps", false, kArtLanes});
}

} // namespace

TEST_CASE("Overview tiles take the height the path leaves and show whole tiles only",
          "[ams][overview-tiles]") {
    using helix::ui::overview_tile_fit;
    // Two units in a 414 px row with 200 px of height for art: each takes half the row.
    auto two = overview_tile_fit(2, 414, 12, 200, 96);
    CHECK(two.across == 2);
    CHECK(two.width == 201);
    // A short column caps the width at what the art's height allows (3:4).
    auto short_col = overview_tile_fit(2, 414, 12, 90, 60);
    CHECK(short_col.width == 120);
    // Twelve units: never below a little under half the largest tile; whole tiles share the
    // row exactly.
    auto many = overview_tile_fit(12, 414, 12, 200, 60);
    CHECK(many.across < 12);
    CHECK(many.width >= 200 * 100 / 75 * 45 / 100);
    CHECK(many.across * many.width + (many.across - 1) * 12 <= 414);
    CHECK(many.across * many.width + (many.across - 1) * 12 > 414 - many.across);
    CHECK(overview_tile_fit(0, 414, 12, 200, 60).across == 0);
}

TEST_CASE("Overview row: a row that fits lets flex share it", "[ams][overview-tiles]") {
    CHECK(helix::ui::overview_peek_card_width(430, 12, {72, 72, 72, 72, 72}) == 0);
    CHECK(helix::ui::overview_peek_card_width(430, 12, {}) == 0);
    // 5 * 77 + 4 * 12 = 433: the row is three pixels short, so it overflows.
    CHECK(helix::ui::overview_peek_card_width(430, 12, {77, 77, 77, 77, 77}) > 0);
    // A mixed row sizes every card by the widest floor.
    CHECK(helix::ui::overview_peek_card_width(430, 12, {72, 72, 72, 72, 100, 72}) >= 100);
}

TEST_CASE("Overview row: an overflowing row leaves the next card cut off",
          "[ams][overview-tiles]") {
    for (int32_t row : {300, 430, 431, 600, 977}) {
        for (int count : {4, 6, 12, 30}) {
            const std::vector<int32_t> mins(static_cast<size_t>(count), 100);
            const int32_t w = helix::ui::overview_peek_card_width(row, 12, mins);
            INFO("row " << row << " count " << count << " width " << w);
            if (count * 100 + (count - 1) * 12 <= row) {
                CHECK(w == 0);
                continue;
            }
            REQUIRE(w >= 100);
            int32_t x = 0;
            while (x + w <= row)
                x += w + 12;
            const int32_t shown = row - x;
            CHECK(shown >= w / 5);
            CHECK(shown <= w * 4 / 5);
        }
    }
}

TEST_CASE_METHOD(PagingFixture, "Overview tile: a unit with art is the art, not a card",
                 "[ams][overview-tiles]") {
    install([](PagedFleet& f) { art_fleet(f, 3); });
    open();

    const auto tiles = cards();
    REQUIRE(tiles.size() == 3);
    for (lv_obj_t* card : tiles) {
        CHECK(lv_obj_get_style_bg_opa(card, LV_PART_MAIN) == LV_OPA_TRANSP);
        CHECK(lv_obj_get_style_border_width(card, LV_PART_MAIN) == 0);
        CHECK(lv_obj_get_child_count(lv_obj_find_by_name(card, "bars_container")) == 0);
        CHECK(lv_obj_find_by_name(card, "slot_count") == nullptr);
        lv_obj_t* art = lv_obj_find_by_name(card, "unit_art");
        REQUIRE(art != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(art));
        CHECK(lv_obj_get_width(art) > 40);
        CHECK(helix::ui::unit_art_is_flattened(art));
        lv_obj_t* name = lv_obj_find_by_name(card, "unit_name");
        REQUIRE(name != nullptr);
        CHECK(lv_obj_get_style_text_align(name, LV_PART_MAIN) == LV_TEXT_ALIGN_CENTER);
        CHECK(std::string(lv_label_get_text(name)).find("ACE ") != std::string::npos);
    }

    tap(tiles[1]);
    CHECK(in_unit_view());
}

TEST_CASE_METHOD(PagingFixture, "Overview tile: a tile with room keeps its readout on itself",
                 "[ams][overview-tiles]") {
    install([](PagedFleet& f) {
        art_fleet(f, 2);
        f.own_number_base = 0;
    });
    open();
    process_lvgl(50);
    for (lv_obj_t* card : cards()) {
        lv_obj_t* room = lv_obj_find_by_name(card, "tile_readout_room");
        REQUIRE(room != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(room));
        lv_area_t c, r;
        lv_obj_get_coords(card, &c);
        lv_obj_get_coords(room, &r);
        CHECK(r.x2 <= c.x2);
    }
}

TEST_CASE_METHOD(
    PagingFixture,
    "Overview tile: a crowded row drops readouts it has no room for and hides cut names",
    "[ams][overview-tiles]") {
    install([](PagedFleet& f) {
        art_fleet(f, 6);
        f.own_number_base = 0;
    });
    open();
    process_lvgl(50);

    lv_obj_t* row = lv_obj_get_parent(cards()[0]);
    lv_obj_update_layout(row);
    REQUIRE(lv_obj_get_scroll_right(row) > 0);
    lv_area_t row_area;
    lv_obj_get_coords(row, &row_area);
    int cut = 0;
    for (lv_obj_t* card : cards()) {
        lv_area_t c;
        lv_obj_get_coords(card, &c);
        lv_obj_t* room = lv_obj_find_by_name(card, "tile_readout_room");
        REQUIRE(room != nullptr);
        lv_obj_t* readout = lv_obj_find_by_name(room, "tile_readout");
        REQUIRE(readout != nullptr);
        CHECK(lv_obj_is_hidden(room) == !helix::ui::overview_tile_holds_readout(
                                            lv_area_get_width(&c), lv_obj_get_width(readout)));
        lv_obj_t* name = lv_obj_find_by_name(card, "unit_name");
        REQUIRE(name != nullptr);
        const bool whole = c.x1 >= row_area.x1 && c.x2 <= row_area.x2;
        cut += whole ? 0 : 1;
        CHECK(lv_obj_get_style_opa(name, LV_PART_MAIN) == (whole ? LV_OPA_COVER : LV_OPA_TRANSP));
    }
    CHECK(cut > 0);
}

TEST_CASE_METHOD(PagingFixture, "Overview tile: a unit with no art is a tile of bars",
                 "[ams][overview-tiles]") {
    install([](PagedFleet& f) {
        art_fleet(f, 2);
        f.specs[1].slots = kNoArtLanes;
    });
    open();

    const auto tiles = cards();
    const auto units = card_units();
    REQUIRE(tiles.size() == 2);
    lv_obj_t* plain = units[0] == 1 ? tiles[0] : tiles[1];
    CHECK(lv_obj_find_by_name(plain, "tile_stage") != nullptr);
    CHECK(lv_obj_get_style_bg_opa(plain, LV_PART_MAIN) == LV_OPA_TRANSP);
    CHECK(lv_obj_get_style_border_width(plain, LV_PART_MAIN) == 0);
    lv_obj_t* bars = lv_obj_find_by_name(plain, "bars_container");
    REQUIRE(bars != nullptr);
    CHECK(lv_obj_get_child_count(bars) == kNoArtLanes);
    CHECK(lv_obj_find_by_name(plain, "unit_logo") == nullptr);
    CHECK(lv_obj_find_by_name(plain, "slot_count") == nullptr);
}

TEST_CASE_METHOD(PagingFixture,
                 "Overview tile: in an overflowing row, art is never narrower than a bars tile",
                 "[ams][overview-tiles]") {
    install([](PagedFleet& f) {
        art_fleet(f, 6);
        for (int u : {1, 3, 5})
            f.specs[static_cast<size_t>(u)].slots = kNoArtLanes;
    });
    open();
    process_lvgl(50);

    lv_obj_t* row = lv_obj_get_parent(cards()[0]);
    lv_obj_update_layout(row);
    REQUIRE(lv_obj_get_scroll_right(row) > 0);
    int32_t bars_width = 0;
    for (lv_obj_t* card : cards()) {
        lv_obj_t* bars = lv_obj_find_by_name(card, "bars_container");
        if (bars && lv_obj_get_child_count(bars) > 0)
            bars_width = LV_MAX(bars_width, lv_obj_get_width(card));
    }
    REQUIRE(bars_width > 0);
    for (lv_obj_t* card : cards()) {
        lv_obj_t* art = lv_obj_find_by_name(card, "unit_art");
        if (!art || lv_obj_is_hidden(art))
            continue;
        INFO("art tile " << lv_obj_get_width(card) << " px, bars tile " << bars_width << " px");
        CHECK(lv_obj_get_width(card) >= bars_width);
    }
}

TEST_CASE_METHOD(PagingFixture, "Overview tile: a unit that gains art becomes a tile",
                 "[ams][overview-tiles]") {
    PagedFleet* fleet = install([](PagedFleet& f) {
        art_fleet(f, 2);
        f.specs[0].slots = kNoArtLanes;
    });
    open();
    REQUIRE(lv_obj_find_by_name(root(), "bars_container") != nullptr);

    fleet->specs[0].slots = kArtLanes;
    AmsState::instance().sync_from_backend();
    settle();
    process_lvgl(50);

    CHECK(lv_obj_get_child_count(lv_obj_find_by_name(root(), "bars_container")) == 0);
}

TEST_CASE_METHOD(PagingFixture, "Overview tile: the readout goes on the smallest breakpoints",
                 "[ams][overview-tiles]") {
    install([](PagedFleet& f) { art_fleet(f, 2); });
    open();

    lv_subject_t* bp = lv_xml_get_subject(nullptr, "ui_breakpoint");
    REQUIRE(bp != nullptr);
    const int original = lv_subject_get_int(bp);
    lv_obj_t* readout = lv_obj_find_by_name(cards()[0], "tile_readout");
    REQUIRE(readout != nullptr);
    for (int tier : {0, 1}) {
        lv_subject_set_int(bp, tier);
        INFO("breakpoint " << tier);
        CHECK(lv_obj_is_hidden(readout));
    }
    for (int tier : {2, 3}) {
        lv_subject_set_int(bp, tier);
        INFO("breakpoint " << tier);
        CHECK_FALSE(lv_obj_is_hidden(readout));
    }
    lv_subject_set_int(bp, original);
}

TEST_CASE_METHOD(PagingFixture, "Overview tile: an overflowing row shows only whole tiles",
                 "[ams][overview-tiles]") {
    // A tile is a tap target: the row shows as many whole tiles as fit, shares its width
    // between them exactly, and scrolls a tile at a time to the rest.
    install([](PagedFleet& f) { art_fleet(f, 12); });
    open();
    process_lvgl(50);

    lv_obj_t* row = lv_obj_get_parent(cards()[0]);
    // A row that narrows sizes its tiles again.
    if (GENERATE(false, true)) {
        lv_obj_set_width(row, lv_obj_get_width(row) * 2 / 3);
        lv_obj_update_layout(row);
        settle();
        process_lvgl(50);
    }
    lv_obj_update_layout(row);
    REQUIRE(lv_obj_get_scroll_right(row) > 0);
    CHECK(lv_obj_get_scroll_snap_x(row) == LV_SCROLL_SNAP_START);
    lv_area_t row_box;
    lv_obj_get_coords(row, &row_box);
    const int32_t content_x2 = row_box.x2 - lv_obj_get_style_pad_right(row, LV_PART_MAIN);
    int whole = 0;
    for (lv_obj_t* card : cards()) {
        lv_area_t box;
        lv_obj_get_coords(card, &box);
        INFO("tile " << box.x1 << ".." << box.x2 << " in a row to " << content_x2);
        const bool inside = box.x2 <= content_x2 + 1;
        const bool outside = box.x1 > content_x2;
        CHECK((inside || outside));
        whole += inside ? 1 : 0;
    }
    CHECK(whole >= 1);
}

// Overview cards: the lane bars come first

namespace {
bool card_shows(lv_obj_t* card, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(card, name);
    REQUIRE(obj != nullptr);
    return !lv_obj_is_hidden(obj);
}
/// The overview's cards, in the order the row lays them out.
std::vector<lv_obj_t*> row_cards(lv_obj_t* row) {
    std::vector<lv_obj_t*> out;
    for (uint32_t i = 0; i < lv_obj_get_child_count(row); ++i)
        out.push_back(lv_obj_get_child(row, static_cast<int32_t>(i)));
    return out;
}
uint32_t bar_count(lv_obj_t* card) {
    lv_obj_t* bars = lv_obj_find_by_name(card, "bars_container");
    REQUIRE(bars != nullptr);
    return lv_obj_get_child_count(bars);
}
} // namespace

TEST_CASE_METHOD(PagingFixture,
                 "Overview cards: a wide card carries its environment on one line under the bars",
                 "[ams][panel][overview][card_fit]") {
    install([](PagedFleet& f) {
        f.specs.resize(2);
        f.own_number_base = 0;
    });
    open();

    CHECK(subject(AmsState::instance().get_cards_env_line_subject()) == 1);
    for (lv_obj_t* card : row_cards(named("unit_cards_row"))) {
        CHECK(bar_count(card) == kSlotsPerUnit);
        CHECK(card_shows(card, "env_indicator"));
        // The line takes the lane count's place, so the card keeps its height.
        CHECK_FALSE(card_shows(card, "slot_count"));
        // The bars span the card's content width, with nothing beside them.
        lv_obj_t* bars = lv_obj_find_by_name(card, "bars_container");
        CHECK(lv_obj_get_width(bars) == lv_obj_get_content_width(card));
    }
}

TEST_CASE_METHOD(PagingFixture,
                 "Overview cards: a narrow row leaves the environment to each unit's page",
                 "[ams][panel][overview][card_fit]") {
    // Twelve units: every card at its minimum width.
    install([](PagedFleet& f) { f.own_number_base = 0; });
    open();

    CHECK(subject(AmsState::instance().get_cards_env_line_subject()) == 0);
    const auto card_list = row_cards(named("unit_cards_row"));
    REQUIRE_FALSE(card_list.empty());
    // The cards have readouts to drop; units are numbered by position here.
    REQUIRE(subject(AmsState::instance().get_env_ind_visible_subject(0)) == 1);
    for (lv_obj_t* card : card_list) {
        CHECK(bar_count(card) == kSlotsPerUnit);
        CHECK_FALSE(card_shows(card, "env_indicator"));
        CHECK(card_shows(card, "slot_count"));
    }
}

TEST_CASE_METHOD(PagingFixture,
                 "Overview cards: a unit with more lanes than fit keeps its lane count",
                 "[ams][panel][overview][card_fit]") {
    install([](PagedFleet& f) {
        f.specs.resize(2);
        f.specs[0].slots = 40;
        f.own_number_base = 0;
    });
    open();

    const auto card_list = row_cards(named("unit_cards_row"));
    REQUIRE(card_list.size() == 2);
    // The row lays the units out by position: the 40-lane unit is first.
    lv_obj_t* wide = card_list[0];
    lv_obj_t* bars = lv_obj_find_by_name(wide, "bars_container");
    const int32_t width = lv_obj_get_content_width(bars);
    const int32_t gap = theme_manager_get_spacing("space_xxs");
    // The bars that fit at the floor width are drawn; the rest are not.
    const auto fit = helix::ui::decide_unit_card_fit(width, 40, 6, gap, 0);
    REQUIRE(fit.bars_shown < 40);
    CHECK(bar_count(wide) == static_cast<uint32_t>(fit.bars_shown));
    CHECK(card_shows(wide, "slot_count"));
    // One answer for the row: the overflowing unit leaves every card's readout
    // to its page.
    CHECK(subject(AmsState::instance().get_cards_env_line_subject()) == 0);
}
