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

#include "ui_bypass_spool_widget.h"
#include "ui_filament_path_canvas.h"
#include "ui_humidity_drop.h"
#include "ui_nav_manager.h"
#include "ui_panel_ams.h"
#include "ui_panel_ams_overview.h"
#include "ui_unit_art.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_paging_fixture.h"
#include "../test_helpers/ams_panel_test_access.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_system_path_plan.h"
#include "theme_manager.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::test::paging;
using helix::ui::fpath::get_data;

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

// [slow]: builds the unit panel and animates each page step.
TEST_CASE_METHOD(PagingFixture, "Unit view: the arrows step one page and stop at the ends",
                 "[ams][pages][panel][slow]") {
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

    // The second hub is its own group: nothing on the first hub's side.
    go_to(10);
    CHECK(data->offpage_before == 0);
    CHECK(data->offpage_after == 1);

    // A dryer starting elsewhere reaches the stubs.
    go_to(2);
    auto* fleet = static_cast<PagedFleet*>(AmsState::instance().get_backend());
    fleet->drying_unit = kOwnNumberBase + 1;
    AmsState::instance().sync_from_backend();
    settle();
    CHECK(data->offpage_before_drying);
    CHECK_FALSE(data->offpage_after_drying);
    CHECK(page_current() == 2);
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

TEST_CASE_METHOD(PagingFixture, "Overview: a rebuilt or torn-down row keeps no old cards",
                 "[ams][pages][panel][overview]") {
    open();
    AmsOverviewPanel& p = panel();
    auto* fleet = static_cast<PagedFleet*>(AmsState::instance().get_backend());
    fleet->specs.push_back({"unit_new", "fps2", false});
    AmsState::instance().bump_slots_version();
    drain();
    process_lvgl(30);
    CHECK(AmsPanelTestAccess::unit_card_units(p).size() == 13);
    helix::ui::destroy_ams_overview_panel_ui();
    CHECK_FALSE(AmsPanelTestAccess::is_open(p));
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

// AmsState's sync and every observer it wakes share one reading (#1777).
TEST_CASE_METHOD(PagingFixture, "Unit view: a backend change costs the open unit view one read",
                 "[ams][pages][panel]") {
    open_at(2);
    auto& ams = AmsState::instance();
    settle();
    const int base = AmsPanelTestAccess::pages_refreshes(panel());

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
