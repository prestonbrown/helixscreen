// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_environment_overlay.h"
#include "ui_ams_zone_overview_overlay.h"
#include "ui_zone_presentation.h"

#include "../test_fixtures.h"
#include "../test_helpers/happy_hare_zone_rig.h"
#include "../test_helpers/zero_lane_numbering.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "lvgl.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::printer;
using namespace helix::ui;

namespace {

EnvironmentZone passive_lane(int gate, float humidity) {
    EnvironmentZone z;
    z.gates = {gate};
    z.unit_index = 0;
    z.env.humidity_pct = humidity;
    z.env.has_humidity = true;
    return z;
}

/// The overview and detail overlays are process-lifetime singletons whose widgets
/// belong to whichever test screen built them, and XMLTestFixture gives each
/// TEST_CASE a fresh screen. Drop any instance an earlier case left behind so
/// create() runs against this case's screen instead of one already torn down.
void reset_overlay_singletons() {
    StaticPanelRegistry::instance().destroy_all();
    helix::ui::UpdateQueue::instance().drain();
}

// Lets a test change unit 0's reported temperature after the overlay has already
// read it once, so a later re-fetch has a single deterministic value to catch.
class RereadMock : public AmsBackendMock {
  public:
    RereadMock() : AmsBackendMock(6) {}
    void set_unit0_temp(float temp_c) {
        override_temp_c_ = temp_c;
    }

    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        if (override_temp_c_ && !info.units.empty() && info.units[0].environment.has_value()) {
            info.units[0].environment->temperature_c = *override_temp_c_;
        }
        return info;
    }

  private:
    std::optional<float> override_temp_c_;
};

} // namespace

TEST_CASE("A zone's verdict follows its humidity, each band owning its upper limit",
          "[ams][zones][presentation]") {
    struct Row {
        float humidity;
        bool measured;
        ZoneVerdict verdict;
    };
    const Row rows[] = {
        {kZoneHumidityOkMax, true, ZoneVerdict::Ok},
        {kZoneHumidityOkMax + 0.1f, true, ZoneVerdict::Marginal},
        {kZoneHumidityMarginalMax, true, ZoneVerdict::Marginal},
        {kZoneHumidityMarginalMax + 0.1f, true, ZoneVerdict::TooHumid},
        {0.0f, false, ZoneVerdict::Unknown}, // a box nobody measures is not a dry box
    };
    for (const auto& row : rows) {
        CAPTURE(row.humidity, row.measured);
        EnvironmentZone z = passive_lane(0, row.humidity);
        z.env.has_humidity = row.measured;
        CHECK(zone_verdict(z) == row.verdict);
    }
}

TEST_CASE("A zone's status says whether it dries, can dry, or can only be watched",
          "[ams][zones][presentation]") {
    struct Row {
        const char* name;
        bool supported, active;
        float humidity;
        ZoneStatusKind kind;
        ZoneVerdict severity;
    };
    const Row rows[] = {
        // Danger colors on a drying zone would flag the cycle that is fixing the reading.
        {"drying", true, true, 70.0f, ZoneStatusKind::Drying, ZoneVerdict::Ok},
        // The color is the only signal a watched-but-undriveable box gives.
        {"passive", false, false, 70.0f, ZoneStatusKind::Passive, ZoneVerdict::TooHumid},
        {"driveable, dry", true, false, 25.0f, ZoneStatusKind::Verdict, ZoneVerdict::Ok},
        {"driveable, wet", true, false, 70.0f, ZoneStatusKind::Verdict, ZoneVerdict::TooHumid},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        EnvironmentZone z = passive_lane(0, row.humidity);
        z.dryer.supported = row.supported;
        z.dryer.active = row.active;
        const ZoneStatus status = zone_status(z);
        CHECK(status.kind == row.kind);
        CHECK(status.severity == row.severity);
    }
}

TEST_CASE("Zone labels: its name, else its lane or its unit, in the backend's own word",
          "[ams][zones][presentation][i18n]") {
    struct Row {
        const char* name;
        std::vector<int> gates;
        int unit;
        LaneNoun noun;
        const char* label;
        const char* slots;
    };
    // Gates and units are zero-based inside, one-based for the user. Happy Hare can report a
    // gate that resolves to no unit (-1), which reads as the system type alone.
    const Row rows[] = {
        {"QuattroBox", {0, 1, 2, 3}, 0, LaneNoun::Slot, "QuattroBox", "Slots 1-4"},
        {"", {4}, 0, LaneNoun::Slot, "Slot 5", "Slot 5"},
        {"", {0, 1}, 0, LaneNoun::Slot, "AFC Unit 1", "Slots 1-2"},
        {"", {0, 1}, 1, LaneNoun::Slot, "AFC Unit 2", "Slots 1-2"},
        {"", {0, 1}, -1, LaneNoun::Slot, "AFC", "Slots 1-2"},
        {"", {}, 0, LaneNoun::Slot, "AFC Unit 1", ""},
        {"", {2}, 0, LaneNoun::Lane, "Lane 3", "Lane 3"},
        {"", {0, 1, 2, 3}, 0, LaneNoun::Lane, "AFC Unit 1", "Lanes 1-4"},
        {"", {0, 1, 2, 3}, 0, LaneNoun::Gate, "AFC Unit 1", "Gates 1-4"},
        {"", {0, 1, 2, 3}, 0, LaneNoun::Feeder, "AFC Unit 1", "Feeders 1-4"},
        {"", {0, 1, 2, 3}, 0, LaneNoun::Tool, "AFC Unit 1", "Tools 1-4"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.label, row.slots);
        EnvironmentZone z;
        z.label = row.name;
        z.gates = row.gates;
        z.unit_index = row.unit;
        CHECK(zone_display_label(z, "Unit", row.noun, "AFC") == row.label);
        CHECK(zone_slot_text(z, row.noun) == row.slots);
    }

    ScopedZeroLaneNumbering zero; // a unit is counted, not a numbered position
    EnvironmentZone z;
    z.gates = {0, 1};
    z.unit_index = 1;
    CHECK(zone_display_label(z, "Unit", LaneNoun::Slot, "AFC") == "AFC Unit 2");
}

TEST_CASE("Zones spanning units are detected", "[ams][zones][presentation]") {
    CHECK_FALSE(zones_span_units({}));
    CHECK_FALSE(zones_span_units({passive_lane(0, 30.0f)}));

    std::vector<EnvironmentZone> same = {passive_lane(0, 30.0f), passive_lane(1, 30.0f)};
    CHECK_FALSE(zones_span_units(same));

    std::vector<EnvironmentZone> across = same;
    across[1].unit_index = 1;
    CHECK(zones_span_units(across));

    // A standalone dryer's chambers each carry their own handle, yet are one device.
    std::vector<EnvironmentZone> chambers = {passive_lane(0, 30.0f), passive_lane(1, 30.0f)};
    for (auto& z : chambers) {
        z.host = helix::printer::ZoneHostKind::Standalone;
        z.device_id = "vds";
    }
    chambers[1].unit_index = 41;
    CHECK_FALSE(zones_span_units(chambers));
    chambers[1].device_id = "other";
    CHECK(zones_span_units(chambers));
}

TEST_CASE_METHOD(XMLTestFixture, "Clicking an overview row opens that zone",
                 "[ams][zones][overview]") {
    reset_overlay_singletons();

    auto backend = helix::test::heated_box_beside_emu();
    auto* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));

    auto zones = raw->get_environment_zones(-1);
    REQUIRE(zones.size() == 3);
    get_ams_zone_overview_overlay().show(lv_screen_active(), zones);
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* rows = lv_obj_find_by_name(lv_screen_active(), "rows_container");
    REQUIRE(rows != nullptr);
    REQUIRE(lv_obj_get_child_count(rows) == 3);

    lv_obj_t* row = lv_obj_get_child(rows, 2);
    REQUIRE(row != nullptr);
    lv_obj_t* button = lv_obj_find_by_name(row, "row_button");
    REQUIRE(button != nullptr);
    lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();

    auto& detail = get_ams_environment_overlay();
    CHECK(detail.zone_count() == 0);
    CHECK(detail.selected_zone_index() == 0);

    // zone_count()/selected_zone_index() read 0 whether or not the click did anything
    // (a freshly-reset detail overlay starts at exactly those values), so they cannot
    // tell "opened zones[2]" apart from "did nothing". The published title can: a
    // single-slot zone's label is derived from its own slot number, which differs
    // between zones[1] and zones[2], so it pins both that show_zone() ran and which
    // row triggered it.
    //
    // Matched as a prefix, not for equality: the title appends a noun for a zone that
    // reads humidity, and rebuilding that here would assert the composition against
    // itself rather than against which row was clicked.
    REQUIRE(zones[2].gates.size() == 1);
    const std::string opened = zone_display_label(zones[2], lv_tr("Unit"), raw->lane_noun(),
                                                  raw->get_system_info().type_name);
    const std::string neighbour = zone_display_label(zones[1], lv_tr("Unit"), raw->lane_noun(),
                                                     raw->get_system_info().type_name);
    REQUIRE(opened != neighbour);
    lv_subject_t* title = lv_xml_get_subject(nullptr, "ams_env_overlay_title_text");
    REQUIRE(title != nullptr);
    const std::string shown = lv_subject_get_string(title);
    CHECK(shown.rfind(opened, 0) == 0);
    CHECK(shown.rfind(neighbour, 0) != 0);

    reset_overlay_singletons();
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(XMLTestFixture, "Unit headers appear only where the set spans units",
                 "[ams][zones][overview]") {
    reset_overlay_singletons();

    auto backend = helix::test::heated_box_beside_emu();
    auto* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));

    auto& overlay = get_ams_zone_overview_overlay();

    // Every zone on the printer: 3 zones over 2 units, so the first row of each unit
    // carries a header and the rest do not.
    overlay.show(lv_screen_active(), raw->get_environment_zones(-1));
    lv_subject_t* count = lv_xml_get_subject(nullptr, "zone_ov_count");
    REQUIRE(count != nullptr);
    REQUIRE(lv_subject_get_int(count) == 3);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "zone_ov_group_hidden_0")) == 0);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "zone_ov_group_hidden_1")) == 0);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "zone_ov_group_hidden_2")) == 1);

    // Activating the list again re-fetches the same scope.
    overlay.on_activate();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(count) == 3);

    {
        ScopedZeroLaneNumbering zero; // a unit is counted, not a numbered position
        overlay.show(lv_screen_active(), raw->get_environment_zones(-1));
        const std::string header =
            lv_subject_get_string(lv_xml_get_subject(nullptr, "zone_ov_group_text_0"));
        CAPTURE(header);
        CHECK(header.find("Unit 1") != std::string::npos);
    }

    // One unit's zones only: nothing to group by, so no header on any row.
    overlay.show(lv_screen_active(), raw->get_environment_zones(1));
    REQUIRE(lv_subject_get_int(count) == 2);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "zone_ov_group_hidden_0")) == 1);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "zone_ov_group_hidden_1")) == 1);

    // An unresolved unit index gets the system type alone for its header. The mock's type
    // name itself contains "Unit", so the whole text is compared.
    EnvironmentZone resolved;
    resolved.gates = {0, 1};
    resolved.unit_index = 0;
    EnvironmentZone unresolved;
    unresolved.gates = {2, 3};
    unresolved.unit_index = -1;
    overlay.show(lv_screen_active(), {resolved, unresolved});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "zone_ov_group_text_1"))) ==
          raw->get_system_info().type_name);

    reset_overlay_singletons();
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(XMLTestFixture, "Returning to the list re-fetches its zones",
                 "[ams][zones][overview]") {
    reset_overlay_singletons();

    auto backend = std::make_unique<RereadMock>();
    backend->set_unit_layout({4, 2});
    backend->set_environment_mode("capped");
    auto* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));

    auto zones = raw->get_environment_zones(-1);
    REQUIRE(zones.size() == 2);

    auto& overlay = get_ams_zone_overview_overlay();
    overlay.show(lv_screen_active(), zones);
    helix::ui::UpdateQueue::instance().drain();

    lv_subject_t* reading0 = lv_xml_get_subject(nullptr, "zone_ov_reading_0");
    REQUIRE(reading0 != nullptr);
    const std::string before = lv_subject_get_string(reading0);
    CHECK(before.find("99") == std::string::npos);

    // Simulate the reading moving while a drilled-into row sat on top of this list,
    // then come back to the top of the stack the way NavigationManager::go_back()
    // would drive it.
    raw->set_unit0_temp(99.0f);
    overlay.on_activate();
    helix::ui::UpdateQueue::instance().drain();

    const std::string after = lv_subject_get_string(reading0);
    CHECK(after != before);
    CHECK(after.find("99") != std::string::npos);

    helix::ui::UpdateQueue::instance().drain();
    reset_overlay_singletons();
    AmsState::instance().set_backend(nullptr);
}
