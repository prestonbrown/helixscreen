// SPDX-License-Identifier: GPL-3.0-or-later
#include "chamber_heater_backend.h"

#include <cmath>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::chamber;

TEST_CASE("dragonbreath backend matches names and ceiling", "[chamber][backend]") {
    const auto* db = backend_by_id("dragonbreath");
    REQUIRE(db != nullptr);
    CHECK(db->discovery_confidence("dragonbreath") == 95);
    CHECK(db->discovery_confidence("heater_generic dragonbreath") == 95);
    CHECK(db->discovery_confidence("heater_generic chamber") == 0);
    CHECK(db->diagnostics_object() == "dragonbreath");
    CHECK(db->filter_fan_pin() == "output_pin dragonbreath_filter");
    CHECK(db->fault_reset_gcode() == "DRAGONBREATH_RESET");
    CHECK(db->reports_element_temp() == true); // ptc_temp rides every frame
    CHECK(db->conservative_max_temp() == 60.0);
    CHECK(db->device_autonomous_control() == false);
}

TEST_CASE("dragonbreath parse rejects foreign payloads", "[chamber][backend]") {
    const auto* db = backend_by_id("dragonbreath");
    for (const char* payload : {R"({"temperature":21.0})", "{}", "7"}) {
        INFO(payload);
        CHECK_FALSE(db->parse_diagnostics(nlohmann::json::parse(payload)).has_value());
    }
}

TEST_CASE("dragonbreath fault codes classify to generic kinds", "[chamber][backend]") {
    const auto* db = backend_by_id("dragonbreath");
    REQUIRE(db != nullptr);

    // Substring-heuristic table: the live "ptc_overtemp" plus the documented
    // families (overheat / sensor-short-open / comms-timeout-watchdog-
    // disconnect). Anything unrecognized is Other, never a vendor leak.
    struct Case {
        const char* code;
        FaultReason expected;
    };
    const Case cases[] = {
        {"ptc_overtemp", FaultReason::Overtemp},
        {"ptc_sensor_fault", FaultReason::SensorFault},
        {"thermistor_open", FaultReason::SensorFault},
        {"comms_timeout", FaultReason::CommsLoss},
        {"host_watchdog", FaultReason::CommsLoss},
        {"link_disconnect", FaultReason::CommsLoss},
        {"mystery_code", FaultReason::Other},
    };
    for (const auto& c : cases) {
        CAPTURE(c.code);
        auto d = db->parse_diagnostics(
            nlohmann::json{{"fault", true}, {"fault_reason", c.code}, {"ptc_temp", 24.9}});
        REQUIRE(d.has_value());
        CHECK(d->fault_reason == c.code); // raw code preserved for logs
        CHECK(d->fault_reason_kind == c.expected);
    }

    // No reason key at all -> no report this frame (nullopt, distinct from
    // the engaged None an explicit null reason classifies to).
    auto nominal = db->parse_diagnostics(nlohmann::json{{"ptc_temp", 24.9}});
    REQUIRE(nominal.has_value());
    CHECK_FALSE(nominal->fault_reason_kind.has_value());
    auto null_reason =
        db->parse_diagnostics(nlohmann::json{{"ptc_temp", 24.9}, {"fault_reason", nullptr}});
    REQUIRE(null_reason.has_value());
    CHECK(null_reason->fault_reason_kind == FaultReason::None);
}

// The stock firmware's Klipper binding publishes no fault, no filtration
// speed and no reset command, so those slots stay unengaged for every frame.
// What it does publish is its own link state and which control loop is
// holding the heater.
TEST_CASE("panda_breath backend: the surfaces stock actually has", "[chamber][backend][1290]") {
    const auto* pb = backend_by_id("panda_breath");
    REQUIRE(pb != nullptr);
    CHECK(pb->discovery_confidence("heater_generic panda_breath") == 95);
    CHECK(pb->discovery_confidence("heater_generic pandabreath") == 95);
    CHECK(pb->discovery_confidence("heater_generic chamber") == 0);
    CHECK(pb->diagnostics_object() == "panda_breath");
    CHECK(pb->filter_fan_pin().empty());        // no filtration pin in the binding
    CHECK(pb->fault_reset_gcode().empty());     // nothing to reset: no fault surface
    CHECK(pb->reports_element_temp() == false); // the PTC temp stays on the appliance
    CHECK(pb->conservative_max_temp() == 60.0);
    CHECK(pb->device_autonomous_control() == true); // stock Auto drives from bed temp
}

// Recognition cannot hinge on one field: Moonraker deltas carry only what
// changed. Any stock-specific key marks the frame ours, and the three keys a
// plain heater also publishes (temperature/target/smoothed_temp) mark nothing,
// or the backend would claim every heater payload in the printer.
TEST_CASE("panda_breath parse: recognition spans the stock schema", "[chamber][backend][1290]") {
    const auto* pb = backend_by_id("panda_breath");
    REQUIRE(pb != nullptr);

    const char* const witnesses[] = {
        "connected",     "work_mode",      "work_on",           "device_target",
        "auto_enabled",  "auto_target",    "auto_filtertemp",   "auto_hotbedtemp",
        "filament_temp", "filament_timer", "remaining_seconds", "filament_drying_active"};
    for (const char* key : witnesses) {
        CAPTURE(key);
        CHECK(pb->parse_diagnostics(nlohmann::json{{key, 0}}).has_value());
    }

    for (const char* shared : {"temperature", "target", "smoothed_temp"}) {
        CAPTURE(shared);
        CHECK_FALSE(pb->parse_diagnostics(nlohmann::json{{shared, 23.0}}).has_value());
    }
    CHECK_FALSE(pb->parse_diagnostics(nlohmann::json::object()).has_value());
    CHECK_FALSE(pb->parse_diagnostics(nlohmann::json::parse("7")).has_value());
}

// Everything the stock binding does not publish stays unengaged, so the state
// layer keeps whatever it last knew instead of showing a cleared fault or a
// stopped fan the device never reported.
TEST_CASE("panda_breath parse leaves absent surfaces unengaged", "[chamber][backend][1290]") {
    const auto* pb = backend_by_id("panda_breath");
    REQUIRE(pb != nullptr);

    auto d = pb->parse_diagnostics(nlohmann::json::parse(R"({
        "temperature":23.0,"target":0.0,"smoothed_temp":23.0,"connected":true,
        "work_mode":1,"work_on":true,"device_target":60.0,"auto_enabled":true,
        "auto_target":45,"auto_filtertemp":30,"auto_hotbedtemp":80,
        "filament_temp":60,"filament_timer":12,"remaining_seconds":0,
        "filament_drying_active":false})"));
    REQUIRE(d.has_value());
    CHECK(d->device_connected == true);
    CHECK(d->externally_controlled == true);
    CHECK_FALSE(d->fault.has_value());
    CHECK_FALSE(d->inhibited.has_value());
    CHECK_FALSE(d->fault_reason.has_value());
    CHECK_FALSE(d->fault_reason_kind.has_value());
    CHECK_FALSE(d->element_temp_c.has_value());
    CHECK_FALSE(d->filter_fan_percent.has_value());
    CHECK_FALSE(d->filter_fan_reason.has_value());
    CHECK_FALSE(d->filter_fan_driver.has_value());
    CHECK_FALSE(d->link_error.has_value());
}

// Stock drives a drying cycle through two commands that take whole hours, and
// the binding refuses anything outside 1-12. The cycle is the appliance
// running itself, so it cannot share the chamber with a print.
TEST_CASE("panda_breath backend: a dryer stock can drive", "[chamber][backend][dryer][1299]") {
    const auto* pb = backend_by_id("panda_breath");
    REQUIRE(pb != nullptr);

    const helix::DryerInfo caps = pb->dryer_capabilities();
    CHECK(caps.supported);
    CHECK_FALSE(caps.allows_during_print);
    CHECK(caps.max_temp_c == 60.0f);
    CHECK(caps.max_duration_min == 720);
    CHECK(caps.duration_step_min == 60);

    CHECK(pb->dryer_start_gcode(55.0f, 240) == "PANDA_BREATH_DRY_START TEMP=55 HOURS=4");
    CHECK(pb->dryer_start_gcode(55.0f, 90) == "PANDA_BREATH_DRY_START TEMP=55 HOURS=2");
    CHECK(pb->dryer_start_gcode(55.0f, 20) == "PANDA_BREATH_DRY_START TEMP=55 HOURS=1");
    CHECK(pb->dryer_start_gcode(55.0f, 5000) == "PANDA_BREATH_DRY_START TEMP=55 HOURS=12");
    CHECK(pb->dryer_start_gcode(54.6f, 60) == "PANDA_BREATH_DRY_START TEMP=55 HOURS=1");
    CHECK(pb->dryer_stop_gcode() == "PANDA_BREATH_DRY_STOP");
}

TEST_CASE("dragonbreath rejection codes classify at the border", "[chamber][backend][rejection]") {
    const auto* db = backend_by_id("dragonbreath");
    REQUIRE(db != nullptr);
    auto parse = [db](const nlohmann::json& frame) {
        auto d = db->parse_diagnostics(frame);
        REQUIRE(d.has_value());
        return *d;
    };

    SECTION("each vendor code lands on one generic kind and cause") {
        struct Row {
            const char* code;
            CommandRejection kind;
            RefusalCause cause;
        };
        const Row rows[] = {
            {"countermanded", CommandRejection::Refused, RefusalCause::TurnedOff},
            {"fault_latched", CommandRejection::Refused, RefusalCause::Fault},
            {"inhibited", CommandRejection::Refused, RefusalCause::Inhibited},
            {"conflict_retries_exhausted", CommandRejection::Conflict, RefusalCause::Unspecified},
            {"revision_conflict", CommandRejection::Conflict, RefusalCause::Unspecified},
            {"auth_failed", CommandRejection::Auth, RefusalCause::Unspecified},
            {"heater_inhibited", CommandRejection::Refused, RefusalCause::Inhibited},
            {"heater_fault", CommandRejection::Refused, RefusalCause::Fault},
            {"power_off", CommandRejection::Refused, RefusalCause::TurnedOff},
            {"something_new", CommandRejection::Refused, RefusalCause::Unspecified},
            {"", CommandRejection::None, RefusalCause::Unspecified},
        };
        for (const auto& r : rows) {
            INFO("code=" << r.code);
            const auto d = parse({{"protocol_error_code", r.code}});
            REQUIRE(d.rejection.has_value());
            CHECK(*d.rejection == r.kind);
            CHECK(d.refusal_cause.value_or(RefusalCause::Unspecified) == r.cause);
            CHECK(d.rejection_code.value_or("?") == r.code);
        }
    }

    SECTION("seq and requested target engage only when carried") {
        const auto d = parse({{"protocol_error", "revision_conflict"},
                              {"protocol_error_code", "revision_conflict"},
                              {"protocol_error_seq", 3},
                              {"protocol_error_target", 60.0}});
        CHECK(d.rejection_seq.value_or(-1) == 3);
        CHECK(d.rejection_target_c.value_or(0.0) == Catch::Approx(60.0));

        const auto delta = parse({{"protocol_error_seq", 4}});
        CHECK_FALSE(delta.rejection.has_value());
        CHECK(delta.rejection_seq.value_or(-1) == 4);
        CHECK_FALSE(delta.rejection_target_c.has_value());

        const auto null_target = parse({{"protocol_error_target", nullptr}});
        REQUIRE(null_target.rejection_target_c.has_value());
        CHECK(std::isnan(*null_target.rejection_target_c));
    }

    SECTION("an older glue's free-text error is never a rejection") {
        const auto d = parse({{"protocol_error", "revision_conflict"}});
        CHECK_FALSE(d.rejection.has_value());
        CHECK(d.link_error.value_or("") == "revision_conflict");

        // Its clearing still reports that nothing is outstanding.
        const auto cleared = parse({{"protocol_error", ""}});
        REQUIRE(cleared.rejection.has_value());
        CHECK(*cleared.rejection == CommandRejection::None);
    }

    SECTION("only the appliance has a route around the gcode queue") {
        CHECK(db->set_target_method() == "printer.dragonbreath.set_target");
        CHECK(backend_by_id("generic")->set_target_method().empty());
        CHECK(backend_by_id("panda_breath")->set_target_method().empty());
    }
}
