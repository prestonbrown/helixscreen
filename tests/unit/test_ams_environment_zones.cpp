// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/qidi_box_test_access.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_afc.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_indx.h"
#include "ams_backend_mock.h"
#include "ams_backend_qidi.h"
#include "ams_environment_zone.h"
#include "ams_state.h"
#include "ams_tool_topology.h"
#include "ams_types.h"
#include "app_globals.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "src/ui/filament/ui_system_path_plan.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/happy_hare_zone_rig.h"

#include <lvgl/lvgl.h>

#include <cstdio>
#include <ctime>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::printer;

TEST_CASE("Zones come back ordered by their lowest gate", "[ams][dryer][zones]") {
    // Interleaved gates: the second box's lanes are not contiguous.
    const auto zones =
        derive_environment_zones({"h_b", "h_a", "h_b", "h_a"}, {"s_b", "s_a", "s_b", "s_a"}, 4);

    REQUIRE(zones.size() == 2);
    CHECK(zones[0].gates == std::vector<int>{0, 2});
    CHECK(zones[1].gates == std::vector<int>{1, 3});
}

// Zone drying state

TEST_CASE("Gate states fold into the zone's drying state", "[ams][dryer][zones][state]") {
    struct Row {
        const char* name;
        std::vector<int> gates;
        std::vector<std::string> states;
        ZoneDryingState expected;
    };
    const Row rows[] = {
        {"no gate in the cycle", {0, 1}, {"", "", "", ""}, ZoneDryingState::Idle},
        {"an active gate", {2, 3}, {"", "", "active", ""}, ZoneDryingState::Active},
        // A backend capping simultaneous heaters leaves later zones waiting.
        {"a queued gate", {1}, {"active", "queued"}, ZoneDryingState::Queued},
        {"another zone's activity", {2, 3}, {"active", "queued", "", ""}, ZoneDryingState::Idle},
        {"active outranks queued", {0, 1}, {"queued", "active"}, ZoneDryingState::Active},
        {"finished", {0, 1}, {"complete", "complete"}, ZoneDryingState::Complete},
        // Happy Hare emits 'canceled' and its header documents 'cancelled'.
        {"one L", {0}, {"canceled"}, ZoneDryingState::Cancelled},
        {"two Ls", {0}, {"cancelled"}, ZoneDryingState::Cancelled},
        {"partly canceled", {0, 1}, {"complete", "canceled"}, ZoneDryingState::Cancelled},
        {"gates past the list", {5, 6}, {"active"}, ZoneDryingState::Idle},
        {"no gates", {}, {"active"}, ZoneDryingState::Idle},
        {"unrecognized", {0}, {"drying-ish"}, ZoneDryingState::Idle},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(fold_zone_drying_state(row.gates, row.states) == row.expected);
    }
}

// Zone selector strategy

// One clamp for what a dryer accepts, shared by every surface that offers a
// preset: the value shown is the value sent.
TEST_CASE("DryerInfo clamps a request to what the dryer accepts", "[ams][dryer][1299]") {
    helix::DryerInfo dryer;
    dryer.min_temp_c = 35.0f;
    dryer.max_temp_c = 60.0f;
    dryer.max_duration_min = 720;

    CHECK(dryer.clamp_temp(80.0f) == 60.0f);
    CHECK(dryer.clamp_temp(20.0f) == 35.0f);
    CHECK(dryer.clamp_temp(50.0f) == 50.0f);

    // Minute granularity by default: only the ceiling applies.
    CHECK(dryer.clamp_duration(90) == 90);
    CHECK(dryer.clamp_duration(900) == 720);

    // Whole-hour firmware: round up, never below one step.
    dryer.duration_step_min = 60;
    CHECK(dryer.clamp_duration(90) == 120);
    CHECK(dryer.clamp_duration(240) == 240);
    CHECK(dryer.clamp_duration(10) == 60);
    CHECK(dryer.clamp_duration(0) == 60);
    CHECK(dryer.clamp_duration(900) == 720);

    // A dryer with a shortest cycle raises a shorter request to it, in whole steps.
    dryer.duration_step_min = 30;
    dryer.min_duration_min = 90;
    CHECK(dryer.clamp_duration(30) == 90);
    CHECK(dryer.clamp_duration(150) == 150);

    // An unset range clamps nothing.
    helix::DryerInfo open;
    open.min_temp_c = 0.0f;
    open.max_temp_c = 0.0f;
    CHECK(open.clamp_temp(95.0f) == 95.0f);
}

using namespace helix;

namespace {

/// AFC has no per-gate heater lists, so it exercises the generic default.
class ZoneSourceHelper : public AmsBackendAfc {
  public:
    ZoneSourceHelper() : AmsBackendAfc(nullptr, nullptr) {}

    AmsSystemInfo& mutable_info() {
        return system_info_;
    }

    DryerInfo get_dryer_info(int unit = 0) const override {
        auto it = dryers_.find(unit);
        return it == dryers_.end() ? DryerInfo{} : it->second;
    }
    AmsError start_drying(float, int, int, int) override {
        return AmsErrorHelper::success();
    }
    AmsError stop_drying(int) override {
        return AmsErrorHelper::success();
    }

    AmsError execute_gcode(const std::string& /*gcode*/) override {
        return AmsErrorHelper::success();
    }

  private:
    std::map<int, DryerInfo> dryers_;
};

/// A unit with @p slot_count lanes starting at @p first_global.
AmsUnit make_unit(int index, const std::string& name, int slot_count, int first_global) {
    AmsUnit u;
    u.unit_index = index;
    u.name = name;
    u.slot_count = slot_count;
    u.first_slot_global_index = first_global;
    for (int i = 0; i < slot_count; ++i) {
        SlotInfo s;
        s.slot_index = i;
        u.slots.push_back(s);
    }
    return u;
}

} // namespace

TEST_CASE("A unit-level sensor makes the whole unit one zone", "[ams][zones][source]") {
    ZoneSourceHelper backend;
    auto& info = backend.mutable_info();
    info.type_name = "AFC";
    info.units = {make_unit(0, "Box_Turtle_1", 4, 0)};
    info.units[0].environment =
        EnvironmentData{.temperature_c = 24.5f, .humidity_pct = 42.0f, .has_humidity = true};

    const auto zones = backend.get_environment_zones();

    REQUIRE(zones.size() == 1);
    CHECK(zones[0].gates == std::vector<int>{0, 1, 2, 3});
    CHECK(zones[0].unit_index == 0);
    CHECK(zones[0].env.humidity_pct == Catch::Approx(42.0f));
    CHECK_FALSE(zones[0].dryer.supported);
}

TEST_CASE("Per-lane sensors make one zone per lane that has one", "[ams][zones][source]") {
    ZoneSourceHelper backend;
    auto& info = backend.mutable_info();
    info.type_name = "AFC";
    // Second unit so the global gate offset is exercised: slot_index is unit-relative,
    // the zone's gates are global. The middle lane has no sensor.
    info.units = {make_unit(0, "Box_Turtle_1", 2, 0), make_unit(1, "EMU", 3, 2)};
    for (size_t lane : {0, 2}) {
        info.units[1].slots[lane].environment =
            EnvironmentData{.temperature_c = 23.0f, .humidity_pct = 31.0f, .has_humidity = true};
    }

    const auto zones = backend.get_environment_zones(1);

    REQUIRE(zones.size() == 2);
    CHECK(zones[0].gates == std::vector<int>{2});
    CHECK(zones[1].gates == std::vector<int>{4});
    CHECK(zones[0].unit_index == 1);
}

using HHZoneHelper = helix::test::HappyHareZoneRig;

TEST_CASE("A capped Happy Hare rig reports a queued zone", "[ams][zones][source]") {
    HHZoneHelper backend;
    auto& info = backend.mutable_info();
    info.type_name = "Happy Hare";
    info.units = {make_unit(0, "MMU", 2, 0)};
    backend.set_per_gate({"heater_generic Box_A", "heater_generic Box_B"},
                         {"temperature_sensor Chamber_A", "temperature_sensor Chamber_B"});
    backend.set_gate_states({"active", "queued"});
    backend.set_heater_temp("heater_generic Box_A", 45.0f);
    backend.set_heater_temp("heater_generic Box_B", 30.0f);

    const auto zones = backend.get_environment_zones();

    REQUIRE(zones.size() == 2);
    CHECK(zones[0].state == ZoneDryingState::Active);
    CHECK(zones[1].state == ZoneDryingState::Queued);
    // Each box reports its own heater, not the global dryer's single reading.
    CHECK(zones[0].dryer.current_temp_c == Catch::Approx(45.0f));
    CHECK(zones[1].dryer.current_temp_c == Catch::Approx(30.0f));
    CHECK(zones[0].dryer.active);
    CHECK_FALSE(zones[1].dryer.active);
}

using json = nlohmann::json;

// Build a 2-box QIDI backend with box1 actively drying and box2 idle.
static std::unique_ptr<helix::test::StartedBackend<AmsBackendQidi>> make_two_box_qidi_one_drying() {
    auto backend = std::make_unique<helix::test::StartedBackend<AmsBackendQidi>>();
    fire_vars(*backend, json{{"box_count", 2}});
    QidiBoxTestAccess::set_clock(*backend, [] { return std::time_t{1'000'000}; });
    QidiBoxTestAccess::set_drying_timer_supported(*backend, true);
    backend->fire_status(
        json{{"heater_generic heater_box1", json{{"temperature", 48.0}, {"target", 55.0}}},
             {"heater_generic heater_box2", json{{"temperature", 24.0}, {"target", 0.0}}}});
    QidiBoxTestAccess::apply_box_extras(
        *backend, json{{"box_drying_state", json{{"box1", json{{"end_time", 1'000'000 + 30 * 60}}},
                                                 {"box2", json{{"end_time", 0}}}}}});
    return backend;
}

TEST_CASE_METHOD(LVGLTestFixture, "A drying box shows on its own unit's dryer subjects only",
                 "[ams][dryer][multi-unit][fanout][mirror][detail]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    ams.set_backend(make_two_box_qidi_one_drying());
    for (const int unit : {0, 1}) {
        CAPTURE(unit);
        const int drying = unit == 0 ? 1 : 0;
        ams.set_dryer_mirror_unit(unit);
        ams.sync_from_backend();
        ams.set_detail_env_unit(unit);
        lv_subject_t* per_unit = ams.get_env_ind_drying_active_subject(unit);
        REQUIRE(per_unit != nullptr);
        CHECK(lv_subject_get_int(per_unit) == drying);
        CHECK(lv_subject_get_int(ams.get_dryer_active_subject()) == drying);
        CHECK(lv_subject_get_int(ams.get_env_ind_detail_drying_active_subject()) == drying);
    }
    ams.deinit_subjects();
}

// AmsState's shared-heater sync: the heat-blocked subject the nozzle controls
// dim on, and the swap preheat latch a nozzle change clears.

using json = nlohmann::json;
using IndxHelper = helix::test::GcodeCaptureBackend<helix::AmsBackendIndx>;

namespace {

helix::PrinterDiscovery indx_discovery() {
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"indx", "save_variables", "extruder",
                                  "gcode_macro TOOL_POSITIONS", "gcode_macro _TOOLCHANGE_VARS",
                                  "gcode_macro CHANGE_TOOL", "gcode_macro PARK_TOOL"}));
    return hw;
}

json mounted(int tool) {
    return json{{"save_variables", {{"variables", {{"active_tool", tool}}}}},
                {"gcode_macro TOOL_POSITIONS", {{"tool_count", 4}}}};
}

int heat_blocked() {
    return lv_subject_get_int(helix::AmsState::instance().get_nozzle_heat_blocked_subject());
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "Shared heater sync: heat_blocked follows the mounted tool and the backend",
                 "[ams][indx][heat][subject]") {
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(true);
    {
        helix::test::RegisteredBackend<IndxHelper> harness;
        harness->set_discovery(indx_discovery());
        for (const int tool : {-1, 1, -1}) {
            CAPTURE(tool);
            harness->feed(mounted(tool));
            ams.sync_from_backend();
            CHECK(heat_blocked() == (tool < 0 ? 1 : 0));
        }
    }
    // The harness cleared the backends: nothing refuses heat any more.
    CHECK(heat_blocked() == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "Shared heater sync: a nozzle change clears the preheat latch",
                 "[ams][indx][heat][subject]") {
    auto& temps = get_printer_state().temperature_state();
    get_printer_state().init_subjects(false);
    temps.init_extruders({"extruder"});
    helix::test::RegisteredBackend<IndxHelper> harness;
    harness->set_discovery(indx_discovery());
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(true);

    harness->feed(mounted(1));
    ams.sync_from_backend();
    get_printer_state().update_from_status(json{{"extruder", {{"target", 250.0}}}});
    REQUIRE(temps.get_active_extruder_last_nonzero_target() == Catch::Approx(250.0));

    // The same nozzle again keeps it: its melt zone still holds that material.
    ams.sync_from_backend();
    CHECK(temps.get_active_extruder_last_nonzero_target() == Catch::Approx(250.0));

    harness->feed(mounted(2));
    ams.sync_from_backend();
    CHECK(temps.get_active_extruder_last_nonzero_target() == Catch::Approx(0.0));
}

TEST_CASE("Shared heater: the backend's answer reaches the tool topology",
          "[ams][indx][tool_state]") {
    IndxHelper backend;
    backend.set_discovery(indx_discovery());
    backend.feed(mounted(1));
    auto topo = helix::build_ams_topology(&backend);
    REQUIRE(topo.has_value());
    CHECK(topo->heads_share_heater);
}

// Per-unit environment subjects cover real rigs: every name a unit card binds
//        resolves, and units past AmsState::kMaxUnits read "no environment data".

using helix::AmsState;

namespace {

/// The eight environment-indicator subjects a unit card binds, in the order
/// ams_unit_card.xml declares them.
constexpr const char* kEnvIndSuffixes[] = {"temp_text",       "humidity_text",    "humidity",
                                           "humidity_status", "humidity_visible", "visible",
                                           "drying_active",   "drying_text"};

std::string env_ind_name(int unit, const char* suffix) {
    char buf[64];
    snprintf(buf, sizeof(buf), "ams_env_ind_%d_%s", unit, suffix);
    return std::string(buf);
}

/// Re-register AmsState's subjects into LVGL's global XML scope. A previous test
/// may have left the singleton initialized with register_xml = false, in which
/// case init_subjects() alone early-returns and registers nothing.
void reinit_ams_subjects_for_xml() {
    AmsState::instance().deinit_subjects();
    AmsState::instance().init_subjects(true);
}

} // namespace

// The cap is a hard edge: a getter that stops bounds-checking turns a dark badge into a UAF.

TEST_CASE_METHOD(LVGLTestFixture, "Environment-subject lookups past the unit cap return nullptr",
                 "[ams][regression]") {
    reinit_ams_subjects_for_xml();

    auto& ams = AmsState::instance();
    for (int unit : {AmsState::kMaxUnits, AmsState::kMaxUnits + 1, -1}) {
        INFO("unit " << unit);
        CHECK(ams.get_env_ind_temp_text_subject(unit) == nullptr);
        CHECK(ams.get_env_ind_humidity_text_subject(unit) == nullptr);
        CHECK(ams.get_env_ind_humidity_status_subject(unit) == nullptr);
        CHECK(ams.get_env_ind_humidity_visible_subject(unit) == nullptr);
        CHECK(ams.get_env_ind_visible_subject(unit) == nullptr);
        CHECK(ams.get_env_ind_drying_active_subject(unit) == nullptr);
        CHECK(ams.get_env_ind_drying_text_subject(unit) == nullptr);
        CHECK(ams.get_unit_temp_subject(unit) == nullptr);
        CHECK(ams.get_unit_humidity_subject(unit) == nullptr);
    }

    // The registration loop and the array bound must be the same number: an
    // ams_env_ind_<kMaxUnits>_* name resolving here would mean the loop ran past
    // the arrays it indexes.
    for (const char* suffix : kEnvIndSuffixes) {
        const std::string name = env_ind_name(AmsState::kMaxUnits, suffix);
        INFO("subject " << name);
        CHECK(lv_xml_get_subject(nullptr, name.c_str()) == nullptr);
    }

    AmsState::instance().deinit_subjects();
}

// A rig past the cap still gets cards, with the badge bound to placeholders that read
// as "no environment data" instead of to nothing.

TEST_CASE_METHOD(LVGLTestFixture, "Unit cards past the cap bind to the always-off placeholders",
                 "[ams][regression]") {
    reinit_ams_subjects_for_xml();

    // Whatever a backend reports, every name a card binds must resolve.
    for (int unit = 0; unit < AmsState::kMaxUnits + 4; ++unit) {
        const auto names = AmsState::env_indicator_subject_names(unit);
        for (const std::string& name :
             {names.temp_text, names.humidity_text, names.humidity, names.humidity_status,
              names.humidity_visible, names.visible, names.drying_active, names.drying_text}) {
            INFO("unit " << unit << " binds " << name);
            CHECK(lv_xml_get_subject(nullptr, name.c_str()) != nullptr);
        }
    }

    // In range, a card binds its own unit's set — not unit 0's, which is what
    // makes each badge show its own box's readings.
    const auto in_range = AmsState::env_indicator_subject_names(4);
    CHECK(in_range.temp_text == "ams_env_ind_4_temp_text");
    CHECK(in_range.visible == "ams_env_ind_4_visible");

    // Past the cap there is no per-unit set, so the card falls back to the
    // placeholders rather than to unit 0's data or to an unregistered name.
    const std::string off_flag = AmsState::kEnvIndOffFlagSubject;
    const std::string off_text = AmsState::kEnvIndOffTextSubject;
    for (int unit : {AmsState::kMaxUnits, AmsState::kMaxUnits + 3, -1}) {
        INFO("unit " << unit);
        const auto over = AmsState::env_indicator_subject_names(unit);
        CHECK(over.temp_text == off_text);
        CHECK(over.humidity_text == off_text);
        CHECK(over.drying_text == off_text);
        CHECK(over.humidity == off_flag);
        CHECK(over.humidity_status == off_flag);
        CHECK(over.humidity_visible == off_flag);
        CHECK(over.visible == off_flag);
        CHECK(over.drying_active == off_flag);
    }

    // The placeholders only do their job if they read as "nothing to show":
    // ams_environment_indicator.xml hides its root on $visible == 0.
    lv_subject_t* flag = lv_xml_get_subject(nullptr, AmsState::kEnvIndOffFlagSubject);
    REQUIRE(flag != nullptr);
    CHECK(lv_subject_get_int(flag) == 0);

    lv_subject_t* text = lv_xml_get_subject(nullptr, AmsState::kEnvIndOffTextSubject);
    REQUIRE(text != nullptr);
    const char* text_value = lv_subject_get_string(text);
    REQUIRE(text_value != nullptr);
    CHECK(std::string(text_value).empty());

    AmsState::instance().deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "AmsState: its XML subjects end with deinit_subjects",
                 "[ams][regression]") {
    reinit_ams_subjects_for_xml();
    std::vector<lv_subject_t*> subjects;
    for (const char* name :
         {"ams_filament_loaded", "ams_supports_bypass", "ams_current_has_weight",
          "ams_slot_0_remaining", "ams_slot_0_name", "ams_slot_0_segment", "ams_env_ind_0_humidity",
          "ams_page_unit_name", "ams_page_unit_logo"}) {
        INFO(name);
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        CHECK(subject->type != LV_SUBJECT_TYPE_INVALID);
        CHECK_FALSE(subject->deinitialized);
        subjects.push_back(subject);
    }
    AmsState::instance().deinit_subjects();
    for (lv_subject_t* subject : subjects) {
        CHECK(subject->deinitialized);
    }
}
