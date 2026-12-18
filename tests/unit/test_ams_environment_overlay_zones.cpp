// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_environment_overlay.h"
#include "ui_ams_zone_overview_overlay.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_unit_art.h"
#include "ui_utils.h"
#include "ui_zone_presentation.h"

#include "../test_fixtures.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/happy_hare_zone_rig.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "standalone_dryer.h"
#include "theme_manager.h"
#include "zone_host.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;
using namespace helix::ui;

namespace helix::ui {
// Friend accessor: private model access without prod-header test methods (L088)
struct AmsEnvironmentOverlayTestAccess {
    static int acting_unit_index(const AmsEnvironmentOverlay& o) {
        return o.acting_unit_index();
    }
    static size_t zones_size(const AmsEnvironmentOverlay& o) {
        return o.zones_.size();
    }
    static DryerSpoolPlaces& spool_places(AmsEnvironmentOverlay& o) {
        return o.spool_places_;
    }
};
} // namespace helix::ui

namespace {

std::vector<EnvironmentZone> capped_rig_zones() {
    AmsBackendMock backend(6);
    backend.set_unit_layout({4, 2});
    backend.set_environment_mode("capped");
    return backend.get_environment_zones();
}

/// The overlay is a process-lifetime singleton whose widgets belong to whichever
/// test screen built it, and XMLTestFixture gives each TEST_CASE a fresh screen.
/// Drop any instance an earlier case left behind so create() runs against this
/// case's screen instead of one already torn down.
void reset_overlay_singleton() {
    // Left open, they cover Home for every later test that asks whether it is.
    while (NavigationManager::instance().has_open_overlays()) {
        NavigationManager::instance().go_back();
        helix::ui::UpdateQueue::instance().drain();
    }
    helix::ui::destroy_static_panels();
    helix::ui::UpdateQueue::instance().drain();
    // The destroyed root waits on the top layer for LVGL's deferred delete, and the
    // navigation stack names it until that delete runs.
    lv_timer_handler();
}

/// A two-unit rig whose unit 0 temperature the test sets, and whose unit 1 can report
/// no environment zones at all.
class ScopedEnvMock : public AmsBackendMock {
  public:
    ScopedEnvMock() : AmsBackendMock(6) {}

    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        if (!info.units.empty() && info.units[0].environment.has_value()) {
            info.units[0].environment->temperature_c = unit0_temp_c;
        }
        return info;
    }

    std::vector<EnvironmentZone> get_environment_zones(int unit) const override {
        auto zones = AmsBackendMock::get_environment_zones(unit);
        if (!unit1_has_zones) {
            zones.erase(std::remove_if(zones.begin(), zones.end(),
                                       [](const EnvironmentZone& z) { return z.unit_index == 1; }),
                        zones.end());
        }
        return zones;
    }

    float unit0_temp_c = 30.0f;
    bool unit1_has_zones = true;
};

std::string subject_text(const char* name) {
    lv_subject_t* subj = lv_xml_get_subject(nullptr, name);
    REQUIRE(subj != nullptr);
    const char* s = lv_subject_get_string(subj);
    return s ? s : "";
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "Switching zones does not rebuild the detail widgets",
                 "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto zones = capped_rig_zones();
    REQUIRE(zones.size() == 2);

    auto& overlay = get_ams_environment_overlay();
    overlay.show_zone(lv_screen_active(), zones, 0, true);
    // push_overlay() queues its whole body through UpdateQueue; drain before the
    // teardown below or the deferred push runs against an already-unregistered widget.
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* card = lv_obj_find_by_name(lv_screen_active(), "details_card");
    REQUIRE(card != nullptr);
    const uint32_t before = lv_obj_get_child_count(card);

    // The capped rig's two zones report different humidity, so the readout is the
    // observable that says the switch actually re-published.
    lv_subject_t* humidity = lv_xml_get_subject(nullptr, "ams_env_overlay_humidity_text");
    REQUIRE(humidity != nullptr);
    const std::string shown_first = lv_subject_get_string(humidity);

    overlay.select_zone(1);

    CHECK(overlay.selected_zone_index() == 1);
    // Same object, same children: a switch re-publishes, it does not rebuild.
    CHECK(lv_obj_find_by_name(lv_screen_active(), "details_card") == card);
    CHECK(lv_obj_get_child_count(card) == before);
    // Without this the case passes when select_zone() moves the index and publishes
    // nothing, which is the whole behaviour it exists to pin.
    CHECK(std::string(lv_subject_get_string(humidity)) != shown_first);

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "A selector is offered only when asked for",
                 "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto zones = capped_rig_zones();
    auto& overlay = get_ams_environment_overlay();

    overlay.show_zone(lv_screen_active(), zones, 0, true);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(overlay.zone_count() == 2);

    // Drilled in from the overview: one zone, no strip, Back returns to the list.
    overlay.show_zone(lv_screen_active(), {zones[1]}, 0, false);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(overlay.zone_count() == 0);

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "The temperature ceiling follows the shown zone",
                 "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto zones = capped_rig_zones();

    // The two boxes must disagree, or this case cannot fail: a ceiling hardcoded to
    // either value, and one that never re-publishes on selection, both pass against a
    // rig whose boxes share a range.
    REQUIRE(zones.size() >= 2);
    REQUIRE(zones[0].dryer.max_temp_c == Catch::Approx(65.0f));
    REQUIRE(zones[1].dryer.max_temp_c == Catch::Approx(90.0f));

    auto& overlay = get_ams_environment_overlay();
    overlay.show_zone(lv_screen_active(), zones, 0, true);
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* label = lv_obj_find_by_name(lv_screen_active(), "temp_range_label");
    REQUIRE(label != nullptr);

    const std::string first = lv_label_get_text(label);
    CHECK(first.find("35") != std::string::npos);
    CHECK(first.find("65") != std::string::npos);
    // The DryerInfo default, which is what a ceiling read off the wrong box would show.
    CHECK(first.find("70") == std::string::npos);

    overlay.select_zone(1);
    helix::ui::UpdateQueue::instance().drain();

    const std::string second = lv_label_get_text(label);
    CHECK(second.find("40") != std::string::npos);
    CHECK(second.find("90") != std::string::npos);
    CHECK(second.find("65") == std::string::npos);

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "Clicking a tab selects that zone", "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto zones = capped_rig_zones();
    auto& overlay = get_ams_environment_overlay();
    overlay.show_zone(lv_screen_active(), zones, 0, true);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(overlay.selected_zone_index() == 0);

    lv_obj_t* strip = lv_obj_find_by_name(lv_screen_active(), "zone_tab_strip");
    REQUIRE(strip != nullptr);
    REQUIRE(lv_obj_get_child_count(strip) == 2);

    // Through the widget, not through select_zone(): the index arrives as the XML
    // event_cb's string user_data, and reading it the wrong way is invisible to any
    // test that calls select_zone() itself.
    lv_obj_send_event(lv_obj_get_child(strip, 1), LV_EVENT_CLICKED, nullptr);

    CHECK(overlay.selected_zone_index() == 1);

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "Zone tabs keep the card-on-flat look", "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto zones = capped_rig_zones();
    auto& overlay = get_ams_environment_overlay();
    overlay.show_zone(lv_screen_active(), zones, 0, true);
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* strip = lv_obj_find_by_name(lv_screen_active(), "zone_tab_strip");
    REQUIRE(strip != nullptr);
    REQUIRE(lv_obj_get_child_count(strip) == 2);
    lv_obj_t* selected = lv_obj_get_child(strip, 0);
    lv_obj_t* idle = lv_obj_get_child(strip, 1);

    // The selected tab is a card; the other is flat. Neither has a border or an
    // underline, and both labels keep the theme's text color.
    CHECK(lv_obj_get_style_bg_opa(selected, LV_PART_MAIN) == LV_OPA_COVER);
    CHECK(lv_color_to_u32(lv_obj_get_style_bg_color(selected, LV_PART_MAIN)) ==
          lv_color_to_u32(theme_manager_get_color("card_bg")));
    CHECK(lv_obj_get_style_bg_opa(idle, LV_PART_MAIN) == LV_OPA_TRANSP);
    CHECK(lv_obj_get_style_border_width(selected, LV_PART_MAIN) == 0);
    CHECK(lv_obj_get_style_border_width(idle, LV_PART_MAIN) == 0);
    CHECK(lv_obj_get_style_radius(selected, LV_PART_MAIN) > 0);
    for (lv_obj_t* tab : {selected, idle}) {
        lv_obj_t* label = lv_obj_find_by_name(tab, "tab_label");
        REQUIRE(label != nullptr);
        CHECK(lv_color_to_u32(lv_obj_get_style_text_color(label, LV_PART_MAIN)) ==
              lv_color_to_u32(theme_manager_get_color("text")));
        lv_obj_t* light = lv_obj_find_by_name(tab, "light_dot");
        CHECK((light == nullptr || lv_obj_is_hidden(light)));
    }

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "The dryer mirror follows the selected zone",
                 "[ams][zones][overlay]") {
    reset_overlay_singleton();

    // AmsState's own subjects (dryer_current_temp_ among them) are separate from this
    // overlay's and separate from XMLTestFixture's per-instance PrinterState, so nothing
    // else in this suite initializes them. Skipping init_subjects() leaves them at
    // lv_subject_t's zero value, whose `type` field is not LV_SUBJECT_TYPE_INT, so
    // lv_subject_set_int() silently no-ops on every write (verified against
    // lib/lvgl/src/core/lv_observer.c). Order matches
    // test_ams_env_overlay_unit_binding.cpp's install_split_humidity_backend(): deinit
    // first (a previous test may have left the singleton half-initialized), install the
    // backend, THEN init_subjects, THEN the initial sync.
    AmsState::instance().deinit_subjects();
    auto backend = std::make_unique<AmsBackendMock>(6);
    backend->set_unit_layout({4, 2});
    backend->set_environment_mode("capped");
    REQUIRE(backend->start().success());
    auto* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();

    auto zones = raw->get_environment_zones(-1);
    REQUIRE(zones.size() == 2);
    REQUIRE(zones[0].unit_index != zones[1].unit_index);

    // AmsState's dryer-follow unit defaults to unit 0, and set_dryer_mirror_unit() no-ops
    // when the value does not change, so opening straight on zone 0 would never actually
    // resync against this test's backend. Point it elsewhere first so the first real call
    // below is a genuine transition.
    AmsState::instance().set_dryer_mirror_unit(-1);

    auto& overlay = get_ams_environment_overlay();
    overlay.show_zone(lv_screen_active(), zones, 0, true);
    helix::ui::UpdateQueue::instance().drain();
    // AmsState has no public getter for the mirrored unit; assert through the dryer
    // subject sync_dryer_from_backend() actually publishes. The capped rig's two
    // dryers differ here (unit 0 is mid-cycle at 55C, unit 1 sits at the DryerInfo
    // default of 0), so the value is the observable that the mirror moved.
    CHECK(lv_subject_get_int(AmsState::instance().get_dryer_current_temp_subject()) == 55);

    overlay.select_zone(1);
    CHECK(lv_subject_get_int(AmsState::instance().get_dryer_current_temp_subject()) == 0);

    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(XMLTestFixture, "Switching tabs retargets the unit the controls act on",
                 "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto backend = std::make_unique<AmsBackendMock>(6);
    backend->set_unit_layout({4, 2});
    backend->set_environment_mode("capped");
    auto* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));

    auto zones = raw->get_environment_zones(-1);
    REQUIRE(zones.size() == 2);
    REQUIRE(zones[0].unit_index != zones[1].unit_index);

    auto& overlay = get_ams_environment_overlay();
    overlay.show_zone(lv_screen_active(), zones, 0, true);
    overlay.select_zone(1);

    // Whatever Start/Stop Drying, the preset dropdown, and Material Comfort would act on
    // must be unit 1's, not the unit the overlay opened on. Title/temp/humidity going
    // zone-based is not enough: the dryer-control call sites still read this directly.
    CHECK(AmsEnvironmentOverlayTestAccess::acting_unit_index(overlay) == zones[1].unit_index);

    helix::ui::UpdateQueue::instance().drain();
    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(XMLTestFixture, "A refresh keeps the zone set the overlay opened on",
                 "[ams][zones][overlay][dryer]") {
    reset_overlay_singleton();
    // Live AmsState subjects, so on_activate()'s observers run the refreshes a real
    // reading change would.
    AmsState::instance().deinit_subjects();
    auto backend = std::make_unique<ScopedEnvMock>();
    backend->set_unit_layout({4, 2});
    backend->set_environment_mode("passive");
    auto* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();
    REQUIRE(raw->get_environment_zones(-1).size() == 2);

    // A reading change on the printer: sync_from_backend() moves the env indicator
    // subjects the overlay observes, and each one refreshes it.
    auto reading_changes = [raw](float temp_c) {
        raw->unit0_temp_c = temp_c;
        AmsState::instance().sync_from_backend();
        helix::ui::UpdateQueue::instance().drain();
    };

    SECTION("an unscoped open keeps every unit's zone") {
        // Capped gives both units a dryer, so the set opens as tabs on this overlay
        // rather than as the zone list.
        raw->set_environment_mode("capped");
        AmsState::instance().sync_from_backend();
        open_environment_for_unit(-1);
        REQUIRE(get_ams_environment_overlay().zone_count() == 2);
        reading_changes(41.0f);
        CHECK(get_ams_environment_overlay().zone_count() == 2);
    }

    SECTION("a unit with zones follows its live reading") {
        open_environment_for_unit(0);
        reading_changes(32.0f);
        REQUIRE(subject_text("ams_env_overlay_temp_text").rfind("32", 0) == 0);
        reading_changes(47.0f);
        CHECK(subject_text("ams_env_overlay_temp_text").rfind("47", 0) == 0);
    }

    SECTION("a unit with no zones stays on its empty state") {
        raw->unit1_has_zones = false;
        open_environment_for_unit(1);
        reading_changes(44.0f);
        CHECK(get_ams_environment_overlay().zone_count() == 0);
        CHECK_FALSE(subject_text("ams_env_overlay_title_text").empty());
    }

    helix::ui::UpdateQueue::instance().drain();
    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(XMLTestFixture, "A refresh does not narrow a non-selector cross-unit set",
                 "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto backend = std::make_unique<AmsBackendMock>(6);
    backend->set_unit_layout({4, 2});
    backend->set_environment_mode("capped");
    AmsState::instance().set_backend(std::move(backend));

    auto zones = AmsState::instance().get_backend()->get_environment_zones(-1);
    REQUIRE(zones.size() == 2);
    REQUIRE(zones[0].unit_index != zones[1].unit_index);

    // with_selector = false: drilled-into detail view or a List
    // presentation too large for tabs. zone_count() reads 0 either way once
    // with_selector_ is false, so it can't tell 1 zone from 2 here; check zones_ itself.
    auto& overlay = get_ams_environment_overlay();
    overlay.show_zone(lv_screen_active(), zones, 0, false);
    REQUIRE(AmsEnvironmentOverlayTestAccess::zones_size(overlay) == 2);

    overlay.refresh();
    CHECK(AmsEnvironmentOverlayTestAccess::zones_size(overlay) == 2);

    helix::ui::UpdateQueue::instance().drain();
    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(XMLTestFixture, "A one-zone unit opens detail with no selector",
                 "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto backend = helix::test::heated_box_beside_emu();
    AmsState::instance().set_backend(std::move(backend));

    auto& overlay = get_ams_environment_overlay();

    // Unit 1 first: two passive lanes, so a selector. Establishing a non-zero count
    // makes the assertion below a transition rather than a value the overlay would
    // report anyway, and the overlay is a singleton that can carry state between tests.
    open_environment_for_unit(1);
    REQUIRE(overlay.zone_count() == 2);

    // Unit 0 of the mixed rig is the single heated enclosure: one zone, no selector.
    open_environment_for_unit(0);

    CHECK(overlay.zone_count() == 0);
    CHECK(lv_obj_find_by_name(lv_screen_active(), "details_card") != nullptr);

    helix::ui::UpdateQueue::instance().drain();
    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(XMLTestFixture, "A unit whose lanes are separate zones opens the list",
                 "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto backend = helix::test::heated_box_beside_emu();
    AmsState::instance().set_backend(std::move(backend));

    auto& overlay = get_ams_environment_overlay();

    // The EMU (unit 1) has a sensor in each of its 2 lanes: uniform and few, so tabs
    // rather than a list. Establishing a non-zero tab count first makes the List
    // assertion below a transition rather than a value the overlay would report anyway.
    open_environment_for_unit(1);
    REQUIRE(overlay.zone_count() == 2);

    // One unit with a sensor in one more lane than a tab strip holds.
    constexpr int kLanes = static_cast<int>(kMaxZoneTabs) + 1;
    auto many_lanes = std::make_unique<helix::test::HappyHareZoneRig>();
    many_lanes->mutable_info().total_slots = kLanes;
    many_lanes->mutable_info().units = {helix::test::zone_rig_unit(0, "EMU", kLanes, 0)};
    std::vector<std::string> sensors;
    for (int lane = 0; lane < kLanes; ++lane) {
        sensors.push_back("temperature_sensor Lane_" + std::to_string(lane));
    }
    many_lanes->set_per_gate(std::vector<std::string>(kLanes), sensors);
    AmsState::instance().set_backend(std::move(many_lanes));

    open_environment_for_unit(0);
    // The List route never touches AmsEnvironmentOverlay, so its own tab count is
    // whatever the earlier Tabs call left it at; the observable that List actually
    // ran is the overview overlay receiving every lane.
    lv_subject_t* overview_count = lv_xml_get_subject(nullptr, "zone_ov_count");
    REQUIRE(overview_count != nullptr);
    CHECK(lv_subject_get_int(overview_count) == kLanes);

    helix::ui::UpdateQueue::instance().drain();
    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(XMLTestFixture, "The cross-unit affordance leaves the list drillable",
                 "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto backend = helix::test::heated_box_beside_emu();
    AmsState::instance().set_backend(std::move(backend));

    // Unit 0's single zone offers the affordance: the printer has zones on unit 1 too.
    open_environment_for_unit(0);
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* subtitle = lv_obj_find_by_name(lv_screen_active(), "subtitle_label");
    REQUIRE(subtitle != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(subtitle));

    // Through the widget, not a direct call: on_all_zones_clicked is only reachable
    // as an XML event_cb.
    lv_obj_send_event(subtitle, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();

    // Left in the stack underneath, the detail overlay would make a row's own
    // show_zone() call below a duplicate push NavigationManager silently ignores,
    // and the tap would appear to do nothing.
    REQUIRE_FALSE(
        NavigationManager::instance().is_panel_in_stack(get_ams_environment_overlay().get_root()));
    REQUIRE(
        NavigationManager::instance().is_panel_on_top(get_ams_zone_overview_overlay().get_root()));

    lv_obj_t* row_button = lv_obj_find_by_name(lv_screen_active(), "row_button");
    REQUIRE(row_button != nullptr);
    lv_obj_send_event(row_button, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(NavigationManager::instance().is_panel_on_top(get_ams_environment_overlay().get_root()));

    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(XMLTestFixture, "A queued zone says what it is waiting for",
                 "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto zones = capped_rig_zones();
    REQUIRE(zones[1].state == ZoneDryingState::Queued);

    auto& overlay = get_ams_environment_overlay();
    overlay.show_zone(lv_screen_active(), zones, 1, true);
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* banner = lv_obj_find_by_name(lv_screen_active(), "queued_banner");
    REQUIRE(banner != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(banner));

    // The banner names the zone being waited on, not a generic "please wait".
    const std::string text =
        lv_label_get_text(lv_obj_find_by_name(lv_screen_active(), "queued_banner_label"));
    CHECK(text.find(zone_display_label(zones[0], "Unit", LaneNoun::Slot, "")) != std::string::npos);

    // Selecting the running zone puts it away.
    overlay.select_zone(0);
    CHECK(lv_obj_is_hidden(banner));

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "A badge scoped to one unit still names the real blocker",
                 "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto backend = std::make_unique<AmsBackendMock>(6);
    backend->set_unit_layout({4, 2});
    backend->set_environment_mode("capped");
    auto* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));

    auto all_zones = raw->get_environment_zones(-1);
    REQUIRE(all_zones.size() == 2);
    REQUIRE(all_zones[1].state == ZoneDryingState::Queued);

    // The badge for unit 1 alone, the way open_environment_for_unit() opens it - not the
    // full-rig set the fixture above hands to show_zone() directly. zones_ therefore never
    // contains unit 0's running zone, so the blocker must be found some other way.
    open_environment_for_unit(all_zones[1].unit_index);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(AmsEnvironmentOverlayTestAccess::zones_size(get_ams_environment_overlay()) == 1);

    const std::string text =
        lv_label_get_text(lv_obj_find_by_name(lv_screen_active(), "queued_banner_label"));
    CHECK(text.find(zone_display_label(all_zones[0], "Unit", raw->lane_noun(), "")) !=
          std::string::npos);
    // Not the fallback that fires when no blocker is found.
    CHECK(text.find("another box") == std::string::npos);

    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(XMLTestFixture, "An idle zone shows no queued banner", "[ams][zones][overlay]") {
    reset_overlay_singleton();
    const auto backend = helix::test::heated_box_beside_emu();
    auto zones = backend->get_environment_zones();

    auto& overlay = get_ams_environment_overlay();
    overlay.show_zone(lv_screen_active(), zones, 1, false);
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* banner = lv_obj_find_by_name(lv_screen_active(), "queued_banner");
    // Proves the banner exists and is being driven, rather than the lookup silently
    // returning null and the assertion passing for the wrong reason.
    REQUIRE(banner != nullptr);
    CHECK(lv_obj_is_hidden(banner));

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "A queued zone shows no progress bar", "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto zones = capped_rig_zones();
    auto& overlay = get_ams_environment_overlay();

    overlay.show_zone(lv_screen_active(), zones, 1, true);
    helix::ui::UpdateQueue::instance().drain();
    // The bar keeps its place and turns invisible, so the unit's picture never moves.
    const auto bar_shown = [](lv_obj_t* b) {
        return !lv_obj_is_hidden(b) && lv_obj_get_style_opa(b, LV_PART_MAIN) > LV_OPA_TRANSP;
    };
    lv_obj_t* bar = lv_obj_find_by_name(lv_screen_active(), "drying_progress_bar");
    REQUIRE(bar != nullptr);
    CHECK_FALSE(bar_shown(bar));

    // The active zone still shows it, so the gate is not simply always-hidden.
    overlay.select_zone(0);
    CHECK(bar_shown(bar));

    // A dry of unknown length has a countdown and no bar.
    auto unknown = capped_rig_zones();
    unknown[0].dryer.duration_min = 0;
    overlay.show_zone(lv_screen_active(), unknown, 0, true);
    helix::ui::UpdateQueue::instance().drain();
    bar = lv_obj_find_by_name(lv_screen_active(), "drying_progress_bar");
    REQUIRE(bar != nullptr);
    CHECK_FALSE(bar_shown(bar));

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "An empty zone set clears a stale queued banner",
                 "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto zones = capped_rig_zones();
    REQUIRE(zones[1].state == ZoneDryingState::Queued);

    auto& overlay = get_ams_environment_overlay();
    overlay.show_zone(lv_screen_active(), zones, 1, true);
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* banner = lv_obj_find_by_name(lv_screen_active(), "queued_banner");
    REQUIRE(banner != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(banner));

    // Re-shown with nothing to display, the way a disconnect or a stale caller might -
    // the banner must not go on naming a zone that is no longer there.
    overlay.show_zone(lv_screen_active(), {}, 0, false);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(lv_obj_is_hidden(banner));
    lv_subject_t* banner_text = lv_xml_get_subject(nullptr, "env_queued_banner_text");
    REQUIRE(banner_text != nullptr);
    CHECK(std::string(lv_subject_get_string(banner_text)).empty());

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "A zone with no attributable unit refuses to start drying",
                 "[ams][zones][overlay]") {
    reset_overlay_singleton();
    auto backend = std::make_unique<AmsBackendMock>();
    backend->set_dryer_enabled(true);
    auto* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));

    // A zone whose gates fall outside every known unit's slot range (HappyHare can
    // report this for a stale gate_count mid-reconfiguration): dryer-capable, but with
    // no single unit to attribute the command to.
    EnvironmentZone indeterminate;
    indeterminate.id = "unattributable";
    indeterminate.unit_index = -1;
    indeterminate.dryer.supported = true;
    indeterminate.dryer.min_temp_c = 35.0f;
    indeterminate.dryer.max_temp_c = 65.0f;
    indeterminate.dryer.max_duration_min = 720;

    auto& overlay = get_ams_environment_overlay();
    overlay.show_zone(lv_screen_active(), {indeterminate}, 0, false);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(raw->get_dryer_info(0).active);

    lv_obj_t* btn = lv_obj_find_by_name(lv_screen_active(), "btn_start");
    REQUIRE(btn != nullptr);
    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);

    // Not commanded: heating an unrelated box would be worse than doing nothing.
    CHECK_FALSE(raw->get_dryer_info(0).active);

    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(XMLTestFixture, "The zone detail names positions in the backend's own word",
                 "[ams][zones][overlay][i18n]") {
    reset_overlay_singleton();

    // Happy Hare's noun is Gate. The detail header and the line under it are read
    // alongside the panel the user tapped from, which already says gate everywhere.
    auto backend = helix::test::heated_box_beside_emu();
    auto* raw = backend.get();
    REQUIRE(raw->lane_noun() == LaneNoun::Gate);
    AmsState::instance().set_backend(std::move(backend));

    auto zones = raw->get_environment_zones(-1);
    const auto multi = std::find_if(zones.begin(), zones.end(),
                                    [](const EnvironmentZone& z) { return z.gates.size() > 1; });
    const auto single = std::find_if(zones.begin(), zones.end(),
                                     [](const EnvironmentZone& z) { return z.gates.size() == 1; });
    REQUIRE(multi != zones.end());
    REQUIRE(single != zones.end());

    auto& overlay = get_ams_environment_overlay();
    lv_subject_t* slots = nullptr;
    lv_subject_t* title = nullptr;

    // A box covering several gates: the line under the header takes the plural.
    overlay.show_zone(lv_screen_active(), {*multi}, 0, false);
    helix::ui::UpdateQueue::instance().drain();
    slots = lv_xml_get_subject(nullptr, "ams_env_overlay_slots_text");
    REQUIRE(slots != nullptr);
    const std::string range = lv_subject_get_string(slots);
    CHECK(range.rfind("Gates ", 0) == 0);
    CHECK(range.find("Slot") == std::string::npos);

    // A single-gate zone has no name of its own, so the header is the position.
    overlay.show_zone(lv_screen_active(), {*single}, 0, false);
    helix::ui::UpdateQueue::instance().drain();
    title = lv_xml_get_subject(nullptr, "ams_env_overlay_title_text");
    REQUIRE(title != nullptr);
    const std::string header = lv_subject_get_string(title);
    CHECK(header.rfind("Gate ", 0) == 0);
    CHECK(header.find("Slot") == std::string::npos);

    slots = lv_xml_get_subject(nullptr, "ams_env_overlay_slots_text");
    REQUIRE(slots != nullptr);
    const std::string one = lv_subject_get_string(slots);
    CHECK(one.rfind("Gate ", 0) == 0);

    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
}

// Standalone dryers on the box screen and the box list

namespace {

/// One two-chamber standalone dryer ("a" and "b") registered for the scope of a test,
/// with every command it receives recorded.
struct StandaloneRig {
    static constexpr const char* kOwner = "plugin:overlay-test";
    struct Start {
        std::string zone;
        float temp_c;
        int minutes;
    };

    std::vector<Start> starts;
    std::vector<std::pair<std::string, bool>> keep_dry_calls;

    explicit StandaloneRig(bool keep_dry = true, bool off_stops_cycle = true) {
        auto& registry = standalone_dryer::StandaloneDryerRegistry::instance();
        registry.init_subjects();
        standalone_dryer::DryerSpec spec;
        spec.id = "vds";
        spec.name = "Test dryer";
        spec.limits = {45.0f, 85.0f, 60, 2880};
        spec.supports_keep_dry = keep_dry;
        spec.keep_dry_off_stops_cycle = keep_dry && off_stops_cycle;
        spec.zones = {{"a", "Chamber A"}, {"b", "Chamber B"}};
        standalone_dryer::DryerControl control;
        control.start = [this](const std::string& zone, int temp_c, int minutes) {
            starts.push_back({zone, static_cast<float>(temp_c), minutes});
            return AmsErrorHelper::success();
        };
        control.stop = [](const std::string&) { return AmsErrorHelper::success(); };
        if (keep_dry) {
            control.set_keep_dry = [this](const std::string& zone, bool on) {
                keep_dry_calls.emplace_back(zone, on);
                return AmsErrorHelper::success();
            };
        }
        REQUIRE(registry.add_dryer(kOwner, std::move(spec), std::move(control)).empty());
    }
    ~StandaloneRig() {
        auto& registry = standalone_dryer::StandaloneDryerRegistry::instance();
        registry.remove_owner(kOwner);
        registry.deinit_subjects();
    }

    /// The registry handle of zone @p zone_id ("a" or "b").
    static int handle(const std::string& zone_id) {
        const std::string suffix = "/" + zone_id;
        for (const auto& z :
             standalone_dryer::StandaloneDryerRegistry::instance().environment_zones()) {
            if (z.id.size() >= suffix.size() &&
                z.id.compare(z.id.size() - suffix.size(), suffix.size(), suffix) == 0) {
                return z.unit_index;
            }
        }
        return -1;
    }

    /// Merge @p reading into zone @p zone_id, as the dryer's owner would.
    static void report(const std::string& zone_id, standalone_dryer::ZoneReading reading) {
        standalone_dryer::DryerReading dryer;
        dryer.zones.emplace_back(zone_id, std::move(reading));
        REQUIRE(standalone_dryer::StandaloneDryerRegistry::instance()
                    .update_dryer(kOwner, "vds", dryer)
                    .empty());
    }
};

int subject_int(const char* name) {
    lv_subject_t* subj = lv_xml_get_subject(nullptr, name);
    REQUIRE(subj != nullptr);
    return lv_subject_get_int(subj);
}

void drain_ui() {
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "A standalone dryer opens on the zone its handle names",
                 "[ams][zones][overlay][standalone]") {
    reset_overlay_singleton();
    StandaloneRig rig;

    open_environment_for_unit(StandaloneRig::handle("b"), ZoneHostKind::Standalone);
    drain_ui();

    auto& overlay = get_ams_environment_overlay();
    CHECK(overlay.zone_count() == 2);
    CHECK(overlay.selected_zone_index() == 1);
    // The title names the device; the tabs carry the chamber names.
    CHECK(subject_text("ams_env_overlay_title_text") == "Test dryer");

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "Start on a standalone zone sends its clamped values to the dryer",
                 "[ams][zones][overlay][standalone]") {
    reset_overlay_singleton();
    StandaloneRig rig;

    open_environment_for_unit(StandaloneRig::handle("b"), ZoneHostKind::Standalone);
    drain_ui();

    lv_textarea_set_text(lv_obj_find_by_name(lv_screen_active(), "temp_input"), "90");
    lv_textarea_set_text(lv_obj_find_by_name(lv_screen_active(), "duration_input"), "2");
    lv_obj_t* start = lv_obj_find_by_name(lv_screen_active(), "btn_start");
    REQUIRE(start != nullptr);
    lv_obj_send_event(start, LV_EVENT_CLICKED, nullptr);
    drain_ui();

    REQUIRE(rig.starts.size() == 1);
    CHECK(rig.starts[0].zone == "b");
    // 90 is over the dryer's 85 ceiling; the screen clamps before it sends.
    CHECK(rig.starts[0].temp_c == 85.0f);
    CHECK(rig.starts[0].minutes == 120);

    // Half an hour is under the dryer's one-hour shortest cycle: the hour is sent.
    lv_textarea_set_text(lv_obj_find_by_name(lv_screen_active(), "duration_input"), "0.5");
    lv_obj_send_event(start, LV_EVENT_CLICKED, nullptr);
    drain_ui();
    REQUIRE(rig.starts.size() == 2);
    CHECK(rig.starts[1].minutes == 60);

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "A standalone dryer's presets fill the fields, clamped to it",
                 "[ams][zones][overlay][standalone]") {
    reset_overlay_singleton();
    StandaloneRig rig;
    standalone_dryer::DryerReading dryer;
    // 95 is over the rig's 85 ceiling.
    dryer.presets = std::vector<DryingPreset>{{"Hot", 95.0f, 180}, {"Mild", 50.0f, 240}};
    REQUIRE(standalone_dryer::StandaloneDryerRegistry::instance()
                .update_dryer(StandaloneRig::kOwner, "vds", dryer)
                .empty());

    open_environment_for_unit(StandaloneRig::handle("a"), ZoneHostKind::Standalone);
    drain_ui();

    lv_obj_t* dropdown = lv_obj_find_by_name(lv_screen_active(), "preset_dropdown");
    REQUIRE(dropdown != nullptr);
    CHECK(lv_dropdown_get_option_count(dropdown) == 2);
    CHECK(std::string(
              lv_textarea_get_text(lv_obj_find_by_name(lv_screen_active(), "temp_input"))) == "85");
    CHECK(std::string(lv_textarea_get_text(
              lv_obj_find_by_name(lv_screen_active(), "duration_input"))) == "3");

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "Changing a running standalone cycle restarts it on the dryer",
                 "[ams][zones][overlay][standalone]") {
    reset_overlay_singleton();
    helix::ui::modal_init_subjects();
    REQUIRE(register_component("modal_dialog"));
    StandaloneRig rig;
    {
        standalone_dryer::ZoneReading reading;
        reading.active = true;
        reading.remaining_min = 120;
        reading.target_temp_c = 55.0f;
        StandaloneRig::report("b", reading);
    }
    open_environment_for_unit(StandaloneRig::handle("b"), ZoneHostKind::Standalone);
    drain_ui();

    lv_textarea_set_text(lv_obj_find_by_name(lv_screen_active(), "temp_input"), "70");
    lv_obj_t* apply = lv_obj_find_by_name(lv_screen_active(), "btn_apply_cycle");
    REQUIRE(apply != nullptr);
    lv_obj_send_event(apply, LV_EVENT_CLICKED, nullptr);
    drain_ui();
    // The dryer cannot change a running cycle: the screen asks, then stops and restarts.
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_primary"), LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    drain_ui();

    REQUIRE(rig.starts.size() == 1);
    CHECK(rig.starts[0].zone == "b");
    CHECK(rig.starts[0].temp_c == 70.0f);
    // The untouched duration restarts on what was left.
    CHECK(rig.starts[0].minutes == 120);

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "The keep-dry row shows only for a dryer that has the mode",
                 "[ams][zones][overlay][standalone]") {
    reset_overlay_singleton();
    {
        StandaloneRig without(/*keep_dry=*/false);
        open_environment_for_unit(StandaloneRig::handle("a"), ZoneHostKind::Standalone);
        drain_ui();
        CHECK(subject_int("ams_env_overlay_keep_dry_visible") == 0);
        reset_overlay_singleton();
    }
    {
        StandaloneRig with(/*keep_dry=*/true);
        open_environment_for_unit(StandaloneRig::handle("a"), ZoneHostKind::Standalone);
        drain_ui();
        CHECK(subject_int("ams_env_overlay_keep_dry_visible") == 1);
        reset_overlay_singleton();
    }
}

TEST_CASE_METHOD(XMLTestFixture, "Turning keep-dry off during a cycle asks first",
                 "[ams][zones][overlay][standalone]") {
    reset_overlay_singleton();
    helix::ui::modal_init_subjects();
    REQUIRE(register_component("modal_dialog"));
    StandaloneRig rig(/*keep_dry=*/true, /*off_stops_cycle=*/true);
    {
        standalone_dryer::ZoneReading reading;
        reading.active = true;
        reading.keep_dry = true;
        reading.remaining_min = 300;
        reading.target_temp_c = 55.0f;
        StandaloneRig::report("b", reading);
    }

    open_environment_for_unit(StandaloneRig::handle("b"), ZoneHostKind::Standalone);
    drain_ui();
    REQUIRE(subject_int("ams_env_overlay_keep_dry_on") == 1);

    lv_obj_t* chip = lv_obj_find_by_name(lv_screen_active(), "keep_dry_chip");
    REQUIRE(chip != nullptr);

    // Turn it off and cancel: nothing was sent, and the chip still shows it on.
    lv_obj_send_event(chip, LV_EVENT_CLICKED, nullptr);
    drain_ui();
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    CHECK(rig.keep_dry_calls.empty());
    lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_secondary"), LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    drain_ui();
    CHECK(rig.keep_dry_calls.empty());

    // Turn it off and confirm: the dryer is told once.
    lv_obj_send_event(chip, LV_EVENT_CLICKED, nullptr);
    drain_ui();
    dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_primary"), LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    drain_ui();
    REQUIRE(rig.keep_dry_calls.size() == 1);
    CHECK(rig.keep_dry_calls[0].first == "b");
    CHECK_FALSE(rig.keep_dry_calls[0].second);

    // The (i) beside the chip explains it in a dialog, so the column never grows.
    REQUIRE(ModalStack::instance().top_dialog() == nullptr);
    lv_obj_send_event(lv_obj_find_by_name(lv_screen_active(), "keep_dry_info_btn"),
                      LV_EVENT_CLICKED, nullptr);
    drain_ui();
    CHECK(ModalStack::instance().top_dialog() != nullptr);

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "An offline dryer disables the controls and says why",
                 "[ams][zones][overlay][standalone]") {
    reset_overlay_singleton();
    StandaloneRig rig;
    open_environment_for_unit(StandaloneRig::handle("a"), ZoneHostKind::Standalone);
    drain_ui();
    REQUIRE(subject_int("ams_env_overlay_controls_enabled") == 1);
    REQUIRE(subject_int("ams_env_overlay_notice_visible") == 0);

    standalone_dryer::DryerReading dryer;
    dryer.offline = true;
    dryer.setup_hint = "Check the USB cable.";
    REQUIRE(standalone_dryer::StandaloneDryerRegistry::instance()
                .update_dryer(StandaloneRig::kOwner, "vds", dryer)
                .empty());
    drain_ui();

    CHECK(subject_int("ams_env_overlay_controls_enabled") == 0);
    // A cycle the dryer still runs can be stopped.
    CHECK(subject_int("ams_env_overlay_stop_enabled") == 1);
    CHECK(subject_int("ams_env_overlay_notice_visible") == 1);
    CHECK(subject_text("ams_env_overlay_notice_text") == "Check the USB cable.");
    lv_obj_t* notice = lv_obj_find_by_name(lv_screen_active(), "dryer_notice_label");
    REQUIRE(notice != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(notice));
    // Stale values are not shown as readings.
    CHECK(subject_int("ams_env_overlay_temp_visible") == 0);
    // What would heat is disabled on screen; stop is not.
    for (const char* name : {"btn_start", "btn_apply_cycle", "preset_dropdown", "temp_input",
                             "duration_input", "humidity_target_input"}) {
        INFO(name);
        CHECK(lv_obj_has_state(lv_obj_find_by_name(lv_screen_active(), name), LV_STATE_DISABLED));
    }
    CHECK_FALSE(
        lv_obj_has_state(lv_obj_find_by_name(lv_screen_active(), "btn_stop"), LV_STATE_DISABLED));

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "A dryer whose owner went away stays on screen, disabled",
                 "[ams][zones][overlay][standalone]") {
    reset_overlay_singleton();
    StandaloneRig rig;
    open_environment_for_unit(StandaloneRig::handle("a"), ZoneHostKind::Standalone);
    drain_ui();
    auto& overlay = get_ams_environment_overlay();
    REQUIRE(AmsEnvironmentOverlayTestAccess::zones_size(overlay) == 2);
    // Starting state: the dryer answers, so the controls are on and nothing is flagged.
    REQUIRE(subject_int("ams_env_overlay_controls_enabled") == 1);
    REQUIRE(subject_int("ams_env_overlay_notice_visible") == 0);

    standalone_dryer::StandaloneDryerRegistry::instance().remove_owner(StandaloneRig::kOwner);
    drain_ui();

    CHECK(AmsEnvironmentOverlayTestAccess::zones_size(overlay) == 2);
    CHECK(subject_int("ams_env_overlay_controls_enabled") == 0);
    // Nothing is left to send a stop to.
    CHECK(subject_int("ams_env_overlay_stop_enabled") == 0);
    CHECK(lv_obj_has_state(lv_obj_find_by_name(lv_screen_active(), "btn_stop"), LV_STATE_DISABLED));
    CHECK(subject_int("ams_env_overlay_notice_visible") == 1);
    // A plugin's dryer says its plugin stopped (the same key the overlay translates).
    CHECK(subject_text("ams_env_overlay_notice_text") ==
          lv_tr("The plugin that drives this dryer stopped. A cycle already running continues on "
                "the dryer."));

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "A standalone zone never moves the AMS dryer mirror",
                 "[ams][zones][overlay][standalone]") {
    reset_overlay_singleton();
    AmsState::instance().deinit_subjects();
    auto backend = std::make_unique<AmsBackendMock>(6);
    backend->set_unit_layout({4, 2});
    backend->set_environment_mode("capped");
    REQUIRE(backend->start().success());
    AmsState::instance().set_backend(std::move(backend));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();

    // Unit 0 is the capped rig's mid-cycle unit (55C); a handle equal to any unit number
    // must not pull the mirror off it.
    AmsState::instance().set_dryer_mirror_unit(-1);
    AmsState::instance().set_dryer_mirror_unit(0);
    const int mirrored = lv_subject_get_int(AmsState::instance().get_dryer_current_temp_subject());
    REQUIRE(mirrored == 55);

    StandaloneRig rig;
    open_environment_for_unit(StandaloneRig::handle("b"), ZoneHostKind::Standalone);
    drain_ui();

    CHECK(lv_subject_get_int(AmsState::instance().get_dryer_current_temp_subject()) == mirrored);
    // Nor does it borrow a filament-system unit's picture.
    CHECK(subject_text("ams_env_overlay_unit_logo").empty());

    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(XMLTestFixture, "The box list groups standalone dryers after the filament system",
                 "[ams][zones][overview][standalone]") {
    reset_overlay_singleton();
    auto backend = helix::test::heated_box_beside_emu();
    AmsState::instance().set_backend(std::move(backend));
    StandaloneRig rig;

    get_ams_zone_overview_overlay().show(lv_screen_active(), all_environment_zones());
    drain_ui();

    // Box on unit 0, two EMU lanes on unit 1, then the dryer's two chambers.
    REQUIRE(subject_int("zone_ov_count") == 5);
    CHECK(subject_int("zone_ov_group_hidden_0") == 0);
    CHECK(subject_int("zone_ov_group_hidden_1") == 0);
    CHECK(subject_int("zone_ov_group_hidden_2") == 1);
    CHECK(subject_int("zone_ov_group_hidden_3") == 0);
    CHECK(subject_int("zone_ov_group_hidden_4") == 1);
    CHECK(subject_text("zone_ov_group_text_3") == "Test dryer");

    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(XMLTestFixture, "View all boxes is offered with no filament system",
                 "[ams][zones][overlay][standalone]") {
    reset_overlay_singleton();
    StandaloneRig rig;

    // One chamber shown, the dryer's other chamber is "more boxes".
    auto zones = standalone_dryer::StandaloneDryerRegistry::instance().environment_zones();
    REQUIRE(zones.size() == 2);
    get_ams_environment_overlay().show_zone(lv_screen_active(), {zones[0]}, 0, false,
                                            zones[0].unit_index, ZoneHostKind::Standalone);
    drain_ui();

    REQUIRE(subject_int("env_all_zones_visible") == 1);

    // With no filament system the link still opens the list, a row opens its own dryer, and
    // the list re-reads the dryer when it is activated again.
    lv_obj_send_event(lv_obj_find_by_name(lv_screen_active(), "subtitle_label"), LV_EVENT_CLICKED,
                      nullptr);
    drain_ui();
    REQUIRE(
        NavigationManager::instance().is_panel_on_top(get_ams_zone_overview_overlay().get_root()));
    REQUIRE(subject_int("zone_ov_count") == 2);

    lv_obj_t* row_button = lv_obj_find_by_name(lv_screen_active(), "row_button");
    REQUIRE(row_button != nullptr);
    lv_obj_send_event(row_button, LV_EVENT_CLICKED, nullptr);
    drain_ui();
    REQUIRE(
        NavigationManager::instance().is_panel_on_top(get_ams_environment_overlay().get_root()));
    lv_obj_send_event(lv_obj_find_by_name(lv_screen_active(), "btn_start"), LV_EVENT_CLICKED,
                      nullptr);
    drain_ui();
    REQUIRE(rig.starts.size() == 1);
    CHECK(rig.starts[0].zone == "a");

    {
        standalone_dryer::ZoneReading reading;
        reading.humidity_pct = 33.0f;
        reading.temperature_c = 40.0f;
        StandaloneRig::report("a", reading);
    }
    get_ams_zone_overview_overlay().on_activate();
    drain_ui();
    CHECK(subject_text("zone_ov_reading_0").rfind("33%", 0) == 0);

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "A faulted dryer can still have keep-dry turned off, not on",
                 "[ams][zones][overlay][standalone]") {
    reset_overlay_singleton();
    StandaloneRig rig(/*keep_dry=*/true, /*off_stops_cycle=*/false);
    {
        standalone_dryer::ZoneReading reading;
        reading.keep_dry = true;
        reading.faults = std::vector<HeaterFault>{HeaterFault::SensorFault};
        StandaloneRig::report("a", reading);
    }
    open_environment_for_unit(StandaloneRig::handle("a"), ZoneHostKind::Standalone);
    drain_ui();

    // Start is blocked, but the keep-dry chip is not.
    REQUIRE(subject_int("ams_env_overlay_controls_enabled") == 0);
    lv_obj_t* chip = lv_obj_find_by_name(lv_screen_active(), "keep_dry_chip");
    REQUIRE(chip != nullptr);
    CHECK_FALSE(lv_obj_has_state(chip, LV_STATE_DISABLED));

    lv_obj_send_event(chip, LV_EVENT_CLICKED, nullptr);
    drain_ui();
    REQUIRE(rig.keep_dry_calls.size() == 1);
    CHECK_FALSE(rig.keep_dry_calls[0].second);

    // With keep-dry off, turning it on is refused: nothing is sent.
    {
        standalone_dryer::ZoneReading reading;
        reading.keep_dry = false;
        reading.faults = std::vector<HeaterFault>{HeaterFault::SensorFault};
        StandaloneRig::report("a", reading);
    }
    get_ams_environment_overlay().refresh();
    drain_ui();
    REQUIRE(subject_int("ams_env_overlay_keep_dry_on") == 0);
    lv_obj_send_event(chip, LV_EVENT_CLICKED, nullptr);
    drain_ui();
    CHECK(rig.keep_dry_calls.size() == 1);

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "One chamber shown alone is named with its dryer",
                 "[ams][zones][overlay][standalone]") {
    reset_overlay_singleton();
    StandaloneRig rig;
    const auto zones = standalone_dryer::StandaloneDryerRegistry::instance().environment_zones();
    REQUIRE(zones.size() == 2);

    get_ams_environment_overlay().show_zone(lv_screen_active(), {zones[1]}, 0, false,
                                            zones[1].unit_index, ZoneHostKind::Standalone);
    drain_ui();

    CHECK(subject_text("ams_env_overlay_title_text") == "Test dryer " + zones[1].label);

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture,
                 "A plugin dryer's row names its driver, a native one has no second line",
                 "[ams][zones][overview][standalone]") {
    reset_overlay_singleton();
    auto standalone_zone = [](const char* id, const char* note) {
        EnvironmentZone z;
        z.id = id;
        z.label = "Chamber";
        z.host = ZoneHostKind::Standalone;
        z.device_id = id;
        z.device_label = id;
        z.unit_index = 40;
        z.source_note = note;
        z.dryer.supported = true;
        return z;
    };

    get_ams_zone_overview_overlay().show(
        lv_screen_active(),
        {standalone_zone("sd/native/a", ""), standalone_zone("sd/plugin:x/b", "Plugin: Demo")});
    drain_ui();

    REQUIRE(subject_int("zone_ov_count") == 2);
    CHECK(subject_int("zone_ov_slots_hidden_0") == 1);
    CHECK(subject_int("zone_ov_slots_hidden_1") == 0);
    CHECK(subject_text("zone_ov_slots_1") == "Plugin: Demo");

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "A standalone zone shows its dryer's drawing, and only its own",
                 "[ams][zones][overlay][standalone][unit-art]") {
    reset_overlay_singleton();
    auto standalone = [](const char* id, const char* drawing) {
        EnvironmentZone z;
        z.id = id;
        z.label = id;
        z.host = ZoneHostKind::Standalone;
        z.drawing = drawing;
        return z;
    };
    // A provider's dryer with a drawing beside a plugin dryer that names none.
    std::vector<EnvironmentZone> zones{standalone("vds/a", "ff_vds"), standalone("plugin/a", "")};
    zones[1].source_note = "Plugin: Demo";

    auto& overlay = get_ams_environment_overlay();
    overlay.show_zone(lv_screen_active(), zones, 0, true);
    drain_ui();
    lv_obj_t* art = lv_obj_find_by_name(lv_screen_active(), "unit_art_picture");
    REQUIRE(art != nullptr);
    CHECK(subject_int("ams_env_overlay_unit_art_visible") == 1);
    CHECK_FALSE(lv_obj_has_flag(art, LV_OBJ_FLAG_HIDDEN));
    // No caption to show: its line takes no room under the picture.
    lv_obj_t* caption = lv_obj_find_by_name(lv_screen_active(), "zone_slots_label");
    REQUIRE(caption != nullptr);
    CHECK(lv_obj_is_hidden(caption));

    overlay.select_zone(1);
    CHECK(subject_int("ams_env_overlay_unit_art_visible") == 0);
    CHECK_FALSE(lv_obj_is_hidden(caption));

    overlay.select_zone(0);
    CHECK(subject_int("ams_env_overlay_unit_art_visible") == 1);
    CHECK_FALSE(lv_obj_has_flag(art, LV_OBJ_FLAG_HIDDEN));
    // The VDS drawing, with its four bays, is back.
    lv_area_t spool;
    lv_point_t outlet;
    CHECK(helix::ui::unit_art_lane_place(art, 3, spool, outlet));
    CHECK_FALSE(helix::ui::unit_art_lane_place(art, 4, spool, outlet));

    // When the frame changes size, the drawing is rendered again at its new size once the
    // layout pass that reported it is over.
    lv_obj_t* frame = lv_obj_find_by_name(lv_screen_active(), "dryer_art_frame");
    REQUIRE(frame != nullptr);
    lv_obj_update_layout(lv_screen_active());
    std::vector<int32_t> rows;
    REQUIRE(helix::ui::unit_art_row_right_edges(art, rows));
    const int32_t before = lv_obj_get_height(art);
    lv_obj_set_height(frame, lv_obj_get_height(frame) / 2);
    lv_obj_update_layout(lv_screen_active());
    drain_ui();
    CHECK(lv_obj_get_height(art) < before);
    CHECK(helix::ui::unit_art_row_right_edges(art, rows));

    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture,
                 "A dryer opened by switching tabs follows the lanes its places link to",
                 "[ams][zones][overlay][dryer_spools]") {
    reset_overlay_singleton();
    AmsState::instance().deinit_subjects();
    auto backend = std::make_unique<AmsBackendMock>(6);
    backend->set_unit_layout({4, 2});
    backend->set_environment_mode("capped");
    REQUIRE(backend->start().success());
    auto* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();

    EnvironmentZone dryer;
    dryer.id = "a";
    dryer.label = "Chamber A";
    dryer.host = ZoneHostKind::Standalone;
    dryer.device_id = "ff_vds";
    dryer.drawing = "ff_vds";
    std::vector<EnvironmentZone> zones = {raw->get_environment_zones(-1).front(), dryer};

    auto& overlay = get_ams_environment_overlay();
    // Opened on the filament system's zone, then switched to the dryer.
    overlay.show_zone(lv_screen_active(), zones, 0, true);
    helix::ui::UpdateQueue::instance().drain();
    overlay.select_zone(1);
    helix::ui::UpdateQueue::instance().drain();

    standalone_dryer::SpoolPosition link;
    link.kind = standalone_dryer::SpoolPosition::Kind::Lane;
    link.lane = 1;
    AmsEnvironmentOverlayTestAccess::spool_places(overlay).set_place(0, link);
    helix::ui::UpdateQueue::instance().drain();

    // The user swaps lane 1's spool: the place drawn beside it follows.
    SlotInfo lane = raw->get_slot_info(1);
    lane.color_rgb = 0x12C0A0;
    helix::test::apply_edit(*raw, 1, lane);
    AmsState::instance().sync_from_backend();
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* art = lv_obj_find_by_name(overlay.get_root(), "unit_art_picture");
    REQUIRE(art != nullptr);
    lv_obj_t* place = unit_art_lane_color_obj(art, 0);
    REQUIRE(place != nullptr);
    CHECK(lv_color_eq(lv_obj_get_style_image_recolor(place, LV_PART_MAIN), lv_color_hex(0x12C0A0)));

    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
}
