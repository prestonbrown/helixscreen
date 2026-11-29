// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The ACE Pro field readers and dryer helpers shared by the ACE and multiACE
// backends (include/ace_slot_parse.h). Pure: no I/O, no LVGL.

#include "../test_helpers/sample_checks.h"
#include "ace_slot_parse.h"

#include <limits>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using namespace helix::ace;

TEST_CASE("parse_slot_color reads a triplet as 0xRRGGBB", "[ace][slot_parse]") {
    CHECK(parse_slot_color(json::array({255, 128, 0})) == 0xFF8000u);
    // Pure black is a real reading (an empty bay), distinct from no reading.
    const auto black = parse_slot_color(json::array({0, 0, 0}));
    REQUIRE(black.has_value());
    CHECK(*black == 0u);
    // Floats read as numbers; extra elements are ignored.
    CHECK(parse_slot_color(json::array({1.0, 2.0, 3.0, 99})) == 0x010203u);
}

TEST_CASE("parse_slot_color refuses what carries no colour", "[ace][slot_parse]") {
    const json bad[] = {json::array({1, 2}),
                        json::array({1, 2, "x"}),
                        json::array({"1", 2, 3}),
                        json::array({nullptr, 2, 3}),
                        json::array(),
                        json::object(),
                        json(nullptr),
                        json(42),
                        json(""),
                        json("   "),
                        json("#"),
                        json("not-a-color"),
                        json("#12345")};
    helix::test::SampleChecks samples;
    for (const auto& v : bad) {
        SAMPLE_CHECK_FALSE(samples, parse_slot_color(v).has_value(), v.dump());
    }
    samples.done(std::size(bad));
}

TEST_CASE("parse_slot_color reads the hex grammar", "[ace][slot_parse]") {
    CHECK(parse_slot_color(json("#FF8000")) == 0xFF8000u);
    CHECK(parse_slot_color(json("FF8000")) == 0xFF8000u);
    CHECK(parse_slot_color(json("#ff8000")) == 0xFF8000u);
}

TEST_CASE("read_slot_material prefers material over type and skips empties", "[ace][slot_parse]") {
    CHECK(read_slot_material(json{{"material", "PLA"}, {"type", "PETG"}}) == "PLA");
    CHECK(read_slot_material(json{{"type", "PETG"}}) == "PETG");
    // An empty `material` states nothing, so `type` still answers.
    CHECK(read_slot_material(json{{"material", ""}, {"type", "ABS"}}) == "ABS");
    CHECK_FALSE(read_slot_material(json{{"material", ""}, {"type", ""}}).has_value());
    CHECK_FALSE(read_slot_material(json::object()).has_value());
    // A non-string value is no reading, and does not shadow `type`.
    CHECK(read_slot_material(json{{"material", 7}, {"type", "TPU"}}) == "TPU");
}

TEST_CASE("read_slot_tool bounds the tool to [0, limit)", "[ace][slot_parse]") {
    CHECK(read_slot_tool(json{{"tool", 0}}, 4) == 0);
    CHECK(read_slot_tool(json{{"tool", 3}}, 4) == 3);
    CHECK_FALSE(read_slot_tool(json{{"tool", 4}}, 4).has_value());
    CHECK_FALSE(read_slot_tool(json{{"tool", -1}}, 4).has_value());
    CHECK_FALSE(read_slot_tool(json{{"tool", 0}}, 0).has_value());
    CHECK_FALSE(read_slot_tool(json{{"tool", 1.5}}, 4).has_value());
    CHECK_FALSE(read_slot_tool(json{{"tool", "2"}}, 4).has_value());
    CHECK_FALSE(read_slot_tool(json{{"tool", true}}, 4).has_value());
    CHECK_FALSE(read_slot_tool(json::object(), 4).has_value());
    // Larger than int: out of range, not wrapped into range.
    CHECK_FALSE(read_slot_tool(json{{"tool", 4294967296LL}}, 4).has_value());
}

TEST_CASE("read_tag_state decodes both the bool and the integer vocabularies",
          "[ace][slot_parse]") {
    CHECK(read_tag_state(json::object()) == TagRead::Silent);
    CHECK(read_tag_state(json{{"rfid", true}}) == TagRead::Identified);
    CHECK(read_tag_state(json{{"rfid", false}}) == TagRead::Memory);
    CHECK(read_tag_state(json{{"rfid", 0}}) == TagRead::InProgress);
    CHECK(read_tag_state(json{{"rfid", 1}}) == TagRead::NoTag);
    CHECK(read_tag_state(json{{"rfid", 2}}) == TagRead::Identified);
    CHECK(read_tag_state(json{{"rfid", 3}}) == TagRead::InProgress);
    // Values outside the documented set read as a read under way, not as a tag.
    CHECK(read_tag_state(json{{"rfid", 9}}) == TagRead::InProgress);
    // Other types say nothing about the reader.
    CHECK(read_tag_state(json{{"rfid", "yes"}}) == TagRead::Silent);
    CHECK(read_tag_state(json{{"rfid", nullptr}}) == TagRead::Silent);
}

TEST_CASE("slot_status_from_string maps the ACE vocabulary", "[ace][slot_parse]") {
    for (const char* s : {"empty", "runout"}) {
        CAPTURE(s);
        CHECK(slot_status_from_string(s) == SlotStatus::EMPTY);
    }
    for (const char* s : {"available", "loaded", "ready", "preload", "running", "feeding",
                          "unwinding", "shifting", "identifying"}) {
        CAPTURE(s);
        CHECK(slot_status_from_string(s) == SlotStatus::AVAILABLE);
    }
    for (const char* s : {"", "unknown", "Empty", "READY", "jammed"}) {
        CAPTURE(s);
        CHECK(slot_status_from_string(s) == SlotStatus::UNKNOWN);
    }
}

TEST_CASE("dryer minutes: remaining rounds up, duration tells minutes from seconds",
          "[ace][slot_parse]") {
    CHECK(dryer_remaining_minutes(0) == 0);
    CHECK(dryer_remaining_minutes(-5) == 0);
    CHECK(dryer_remaining_minutes(1) == 1);
    CHECK(dryer_remaining_minutes(59) == 1);
    CHECK(dryer_remaining_minutes(60) == 1);
    CHECK(dryer_remaining_minutes(61) == 2);
    CHECK(dryer_remaining_minutes(3600) == 60);

    // The ACE Pro states minutes up to 480; anything above is the ACE 2 Pro's seconds.
    CHECK(dryer_duration_minutes(30) == 30);
    CHECK(dryer_duration_minutes(480) == 480);
    CHECK(dryer_duration_minutes(481) == 9);
    CHECK(dryer_duration_minutes(7200) == 120);
}

TEST_CASE("check_dryer_request accepts the hardware range inclusive of both ends",
          "[ace][slot_parse]") {
    const DryerInfo d = ace_pro_dryer_info();
    CHECK_FALSE(check_dryer_request(d, 35.0f, 1).has_value());
    CHECK_FALSE(check_dryer_request(d, 55.0f, 720).has_value());
    CHECK_FALSE(check_dryer_request(d, 45.0f, 240).has_value());

    const auto cold = check_dryer_request(d, 34.9f, 60);
    REQUIRE(cold.has_value());
    CHECK(cold->result == AmsResult::COMMAND_FAILED);
    CHECK(check_dryer_request(d, 55.1f, 60).has_value());
    CHECK(check_dryer_request(d, 45.0f, 0).has_value());
    CHECK(check_dryer_request(d, 45.0f, -1).has_value());
    CHECK(check_dryer_request(d, 45.0f, 721).has_value());
}

TEST_CASE("check_dryer_request refuses a temperature that is not a number", "[ace][slot_parse]") {
    const DryerInfo d = ace_pro_dryer_info();
    CHECK(check_dryer_request(d, std::numeric_limits<float>::quiet_NaN(), 60).has_value());
}

TEST_CASE("restart_request keeps the cycle's target and what is left of it", "[ace][slot_parse]") {
    DryerInfo running = ace_pro_dryer_info();
    running.target_temp_c = 50.0f;
    running.duration_min = 240;
    running.remaining_min = 90;

    // Explicit values win.
    CHECK(restart_request(running, 45.0f, 120) == std::pair<float, int>{45.0f, 120});
    // A negative temperature keeps the target; a negative duration keeps the time left.
    CHECK(restart_request(running, -1.0f, 120) == std::pair<float, int>{50.0f, 120});
    CHECK(restart_request(running, 45.0f, -1) == std::pair<float, int>{45.0f, 90});
    // No remaining time reported: the session length stands in.
    running.remaining_min = 0;
    CHECK(restart_request(running, -1.0f, -1) == std::pair<float, int>{50.0f, 240});
    // Zero is a value, not "keep".
    CHECK(restart_request(running, 0.0f, 0) == std::pair<float, int>{0.0f, 0});
}

TEST_CASE("DryerDelta applies only the fields it carries", "[ace][slot_parse]") {
    DryerInfo d = ace_pro_dryer_info();
    d.target_temp_c = 50.0f;
    d.remaining_min = 30;

    DryerDelta empty;
    empty.apply(d);
    CHECK(d.target_temp_c == 50.0f);
    CHECK(d.remaining_min == 30);
    CHECK_FALSE(d.active);

    DryerDelta delta;
    delta.active = true;
    delta.remaining_min = 12;
    delta.apply(d);
    CHECK(d.active);
    CHECK(d.remaining_min == 12);
    CHECK(d.target_temp_c == 50.0f);
}

TEST_CASE("apply_dryer_state leaves the dryer alone when the frame has none", "[ace][slot_parse]") {
    DryerInfo d = ace_pro_dryer_info();
    d.target_temp_c = 48.0f;
    d.duration_min = 200;
    apply_dryer_state(json{{"slots", json::array()}}, d);
    CHECK(d.target_temp_c == 48.0f);
    CHECK(d.duration_min == 200);
    CHECK_FALSE(d.active);
}

TEST_CASE("yield_to_record clears only the fields the record states", "[ace][slot_parse]") {
    ams::Observation hub(ams::ObservationSource::Firmware);
    hub.color_rgb = 0x112233u;
    hub.material = "PLA";
    hub.brand = "Acme";

    ams::Observation record(ams::ObservationSource::Record);
    record.material = "PETG";
    std::optional<ams::Observation> rec = record;
    yield_to_record(hub, rec);
    CHECK(hub.color_rgb.has_value());
    CHECK_FALSE(hub.material.has_value());
    CHECK(hub.brand.has_value());

    yield_to_record(hub, std::nullopt);
    CHECK(hub.color_rgb.has_value());
    CHECK(hub.brand.has_value());
}
