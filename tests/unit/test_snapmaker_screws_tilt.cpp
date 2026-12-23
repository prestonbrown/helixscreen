// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_snapmaker_screws_tilt.cpp
 * @brief Mapping the Snapmaker U1 [auto_screws_tilt_adjust] status object
 *
 * The U1 replaces upstream SCREWS_TILT_CALCULATE with a firmware module whose
 * result arrives as a status object instead of console lines. These tests pin
 * the mapping from that object to the ScrewTiltResult set the rest of the
 * screws-tilt UI already consumes:
 *
 *   - diff_mm = target_z - base_point_i; positive renders CW, negative CCW
 *     (the same sign convention as upstream, which uses z_base - z)
 *   - target_z is read from the status field, never recomputed from the base
 *     points: the firmware's adjust_screws path re-derives it as a midrange
 *     after a tuning round, so the field is not always the mean
 *   - magnitude in clock-minutes via screw_minutes_for_mm(mm, pitch)
 *   - NO screw is a reference: upstream picks screw1 as a zero base, Snapmaker
 *     measures every screw against the MEAN of the four (target_z), so there
 *     is no base screw to exempt from adjustment
 *   - z_height is the probed base_point_i
 *   - a missing/null base_point or target_z is an error, never a screw silently
 *     zeroed to read as a level bed
 *
 * Coordinates and names come from configfile.settings.auto_screws_tilt_adjust
 * (screw1..4 as "x,y" and screw1_name..4_name).
 */

#include "calibration_types.h"
#include "snapmaker_screws_tilt.h"

#include <json.hpp> // nlohmann/json from libhv

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

// Real U1 coordinates and names, verbatim from the device's
// configfile.settings.auto_screws_tilt_adjust section.
const json kU1ConfigSection = {
    {"screw1", "15,15"},
    {"screw2", "255,15"},
    {"screw3", "255,255"},
    {"screw4", "15,255"},
    {"screw1_name", "front left screw"},
    {"screw2_name", "front right screw"},
    {"screw3_name", "rear right screw"},
    {"screw4_name", "rear left screw"},
};

/// A status object in the shape the U1 publishes. target_z is the mean of the
/// four base points, as the firmware defines it.
json make_status(float target_z, float base1, float base2, float base3, float base4) {
    return {
        {"target_z", target_z},
        {"base_point1", base1},
        {"base_point2", base2},
        {"base_point3", base3},
        {"base_point4", base4},
        // Fields the mapper must tolerate without needing; a parser that
        // rejects the payload because of them would break on every real U1.
        {"min_z", base1},
        {"max_z", base4},
        {"current_point", 4},
    };
}

/**
 * A clearly tilted bed: diffs of +0.25 / -0.15 / +0.075 / -0.175 mm about the
 * mean. Signed minutes on an M3 (0.5mm) pitch: +30 / -18 / +9 / -21.
 */
const json kTiltedStatus = [] { return make_status(0.4f, 0.15f, 0.55f, 0.325f, 0.575f); }();

/// The same bed within 0.015mm of level: diffs of ±0.015 / ±0.010 mm.
const json kLevelStatus = [] { return make_status(0.4f, 0.385f, 0.415f, 0.39f, 0.41f); }();

} // namespace

TEST_CASE("parse_auto_screws_tilt maps status fields to ScrewTiltResult",
          "[calibration][screws_tilt][auto_screws]") {
    const AutoScrewsTiltResults res =
        parse_auto_screws_tilt(kTiltedStatus, kU1ConfigSection, kScrewPitchM3Mm);

    REQUIRE(res.ok());
    REQUIRE(res.screws.size() == 4);

    SECTION("coords and names come from the configfile section, in screw order") {
        REQUIRE(res.screws[0].screw_name == "front left screw");
        REQUIRE(res.screws[0].x_pos == Catch::Approx(15.0f));
        REQUIRE(res.screws[0].y_pos == Catch::Approx(15.0f));

        REQUIRE(res.screws[1].screw_name == "front right screw");
        REQUIRE(res.screws[1].x_pos == Catch::Approx(255.0f));
        REQUIRE(res.screws[1].y_pos == Catch::Approx(15.0f));

        REQUIRE(res.screws[2].screw_name == "rear right screw");
        REQUIRE(res.screws[2].x_pos == Catch::Approx(255.0f));
        REQUIRE(res.screws[2].y_pos == Catch::Approx(255.0f));

        REQUIRE(res.screws[3].screw_name == "rear left screw");
        REQUIRE(res.screws[3].x_pos == Catch::Approx(15.0f));
        REQUIRE(res.screws[3].y_pos == Catch::Approx(255.0f));
    }

    SECTION("adjustment strings use the existing CW/CCW TT:MM format") {
        REQUIRE(res.screws[0].adjustment == "CW 00:30");
        REQUIRE(res.screws[1].adjustment == "CCW 00:18");
        REQUIRE(res.screws[2].adjustment == "CW 00:09");
        REQUIRE(res.screws[3].adjustment == "CCW 00:21");
    }

    SECTION("z_height is the probed base_point") {
        REQUIRE(res.screws[0].z_height == Catch::Approx(0.15f));
        REQUIRE(res.screws[1].z_height == Catch::Approx(0.55f));
        REQUIRE(res.screws[2].z_height == Catch::Approx(0.325f));
        REQUIRE(res.screws[3].z_height == Catch::Approx(0.575f));
    }

    SECTION("no screw is a reference - the U1 measures against the mean") {
        // Upstream's first screw is a zero base; Snapmaker's target_z is the
        // mean of all four, so every screw can carry a real adjustment. A
        // reference flag here would hide a genuine correction from the user.
        for (const auto& screw : res.screws) {
            INFO("screw " << screw.screw_name);
            REQUIRE_FALSE(screw.is_reference);
        }
    }
}

TEST_CASE("parse_auto_screws_tilt reads the target_z field, not a recomputed mean",
          "[calibration][screws_tilt][auto_screws]") {
    // The firmware's adjust_screws path re-derives target_z as a midrange, so the
    // field is not always the mean: 0.5 here, against a mean of 0.4.
    const AutoScrewsTiltResults res = parse_auto_screws_tilt(
        make_status(0.5f, 0.15f, 0.55f, 0.325f, 0.575f), kU1ConfigSection, kScrewPitchM3Mm);
    REQUIRE(res.ok());
    REQUIRE(res.screws.size() == 4);
    CHECK(res.screws[0].signed_adjustment_minutes() == 42);
    CHECK(res.screws[1].signed_adjustment_minutes() == -6);
    CHECK(res.screws[2].signed_adjustment_minutes() == 21);
    CHECK(res.screws[3].signed_adjustment_minutes() == -9);
}

// The U1's wheel thread is unknown, so the verdict must not depend on the pitch (M3 and
// M6 are the extremes of Klipper's table); the spread in minutes does.
TEST_CASE("parse_auto_screws_tilt verdicts are invariant to thread pitch",
          "[calibration][screws_tilt][auto_screws]") {
    for (const auto& [status, verdict] :
         {std::pair{kTiltedStatus, ScrewLevelVerdict::NEEDS_ADJUSTMENT},
          {kLevelStatus, ScrewLevelVerdict::LEVEL}}) {
        CAPTURE(status.dump());
        const auto m3 = parse_auto_screws_tilt(status, kU1ConfigSection, kScrewPitchM3Mm);
        const auto m6 = parse_auto_screws_tilt(status, kU1ConfigSection, kScrewPitchM6Mm);
        REQUIRE(m3.ok());
        REQUIRE(m6.ok());
        const ScrewLevelReport r3 = evaluate_screw_level(m3.screws, kScrewPitchM3Mm);
        const ScrewLevelReport r6 = evaluate_screw_level(m6.screws, kScrewPitchM6Mm);
        CHECK(r3.verdict == verdict);
        CHECK(r6.verdict == verdict);
        CHECK(r3.spread_minutes != r6.spread_minutes);
    }
}

// Unusable payloads are errors, never zero-valued screws

TEST_CASE("parse_auto_screws_tilt fails loudly on unusable payloads",
          "[calibration][screws_tilt][auto_screws]") {
    struct Row {
        const char* field;
        bool null; // Klipper emits JSON nulls for keys a printer does not define
    };
    const Row rows[] = {
        {"base_point3", false}, {"base_point2", true}, {"target_z", false}, {"target_z", true}};
    for (const Row& r : rows) {
        CAPTURE(r.field, r.null);
        json status = make_status(0.4f, 0.15f, 0.55f, 0.325f, 0.575f);
        if (r.null) {
            status[r.field] = nullptr;
        } else {
            status.erase(r.field);
        }
        const AutoScrewsTiltResults res =
            parse_auto_screws_tilt(status, kU1ConfigSection, kScrewPitchM3Mm);
        CHECK_FALSE(res.ok());
        CHECK(res.screws.empty());
        CHECK(res.error.find(r.field) != std::string::npos);
        // The downstream judge must not render a partial set as green.
        CHECK(evaluate_screw_level(res.screws, kScrewPitchM3Mm).verdict ==
              ScrewLevelVerdict::PARSE_ERROR);
    }
}

// Held-state predicate: is a leftover calibration state safe to clear?

TEST_CASE("auto_screws stale_calibration_state decides a held state is safe to clear",
          "[calibration][screws_tilt][auto_screws]") {
    using helix::snapmaker::screws_tilt::kMainStateScrewsTiltAdjust;
    using helix::snapmaker::screws_tilt::stale_calibration_state;

    SECTION("a terminal or never-started probe step is stale") {
        for (const char* step :
             {"adjust_idle", "adjust_complete", "adjust_failed", "adjust_homing_failed",
              "adjust_plate_detection_error", "adjust_aborted"}) {
            CAPTURE(step);
            REQUIRE(stale_calibration_state(kMainStateScrewsTiltAdjust, step));
        }
    }

    SECTION("every other probe step means work in flight - never stale") {
        for (const char* step :
             {"adjust_start", "adjust_homing", "adjust_homing_done", "adjust_plate_detecting",
              "adjust_plate_detected", "adjust_reset_to_initial", "adjust_probe_refpoint",
              "adjust_refpoint_done", "adjust_aborting", "adjust_probing", "adjust_wait_manual",
              "adjust_next_point_adjust", "adjust_verify"}) {
            CAPTURE(step);
            REQUIRE_FALSE(stale_calibration_state(kMainStateScrewsTiltAdjust, step));
        }
    }

    SECTION("an unknown probe step is not stale") {
        REQUIRE_FALSE(stale_calibration_state(kMainStateScrewsTiltAdjust, "adjust_bogus"));
        REQUIRE_FALSE(stale_calibration_state(kMainStateScrewsTiltAdjust, ""));
    }

    SECTION("a main_state that is not SCREWS_TILT_ADJUST is never ours to clear") {
        REQUIRE_FALSE(stale_calibration_state(0, "adjust_idle"));
        REQUIRE_FALSE(stale_calibration_state(3, "adjust_complete"));
    }
}

// Field accessors over status snapshots and query responses

namespace {

/// Shape of a printer.objects.query response carrying @p status.
json query_response(const json& status) {
    return {{"result", {{"status", status}}}};
}

} // namespace

TEST_CASE("auto_screws main_state_from_status reads the one field we subscribe for",
          "[calibration][screws_tilt][auto_screws]") {
    using helix::snapmaker::screws_tilt::main_state_from_status;
    const std::pair<json, std::optional<int>> rows[] = {
        {{{"machine_state_manager", {{"main_state", 8}}}}, 8},
        {{{"machine_state_manager", {{"main_state", 0}}}}, 0},
        {{{"toolhead", {{"x", 1}}}}, std::nullopt},
        {{{"machine_state_manager", json::object()}}, std::nullopt},
        {{{"machine_state_manager", {{"main_state", "8"}}}}, std::nullopt},
    };
    for (const auto& [status, want] : rows) {
        CAPTURE(status.dump());
        CHECK(main_state_from_status(status) == want);
    }
}

TEST_CASE("auto_screws plate_still_on_bed matches the not-removed failure",
          "[calibration][screws_tilt][auto_screws]") {
    using helix::snapmaker::screws_tilt::plate_still_on_bed;

    SECTION("the fault code, wrapped however Moonraker carries it") {
        REQUIRE(plate_still_on_bed(
            "Klippy Host Error: '0003-0530-0000-0011: The plate has not been removed'"));
    }

    SECTION("a phrase without a code does not match") {
        // The code is the identity; the wording is the firmware's to change.
        REQUIRE_FALSE(plate_still_on_bed("The plate has not been removed"));
    }

    SECTION("any other failure is a genuine detection problem") {
        REQUIRE_FALSE(plate_still_on_bed("inductance coil fault"));
        REQUIRE_FALSE(plate_still_on_bed(""));
        // The opposite assertion's error: the sheet is OFF and PRESENCE=1
        // was asked to confirm it ON. Not our verdict.
        REQUIRE_FALSE(plate_still_on_bed("0003-0530-0000-0010: The plate has been removed"));
    }
}

TEST_CASE("auto_screws results_from_query maps a probe-result query response",
          "[calibration][screws_tilt][auto_screws]") {
    using helix::snapmaker::screws_tilt::results_from_query;

    SECTION("status object plus configfile section map to screw results") {
        const json response = query_response(
            {{helix::snapmaker::screws_tilt::kModuleName, kTiltedStatus},
             {"configfile", {{"settings", {{"auto_screws_tilt_adjust", kU1ConfigSection}}}}}});

        const AutoScrewsTiltResults res = results_from_query(response);
        REQUIRE(res.ok());
        REQUIRE(res.screws.size() == 4);
        REQUIRE(res.screws[0].screw_name == "front left screw");
    }

    SECTION("a missing configfile section still maps - coords and names are optional") {
        const json response =
            query_response({{helix::snapmaker::screws_tilt::kModuleName, kTiltedStatus}});

        const AutoScrewsTiltResults res = results_from_query(response);
        REQUIRE(res.ok());
        REQUIRE(res.screws.size() == 4);
        REQUIRE(res.screws[0].screw_name.empty());
    }

    SECTION("a missing status object is an error, never an empty level bed") {
        const AutoScrewsTiltResults res =
            results_from_query(query_response({{"configfile", json::object()}}));
        REQUIRE_FALSE(res.ok());
        REQUIRE(res.screws.empty());
        REQUIRE(evaluate_screw_level(res.screws, kScrewPitchM3Mm).verdict ==
                ScrewLevelVerdict::PARSE_ERROR);
    }
}

TEST_CASE("screw coordinates read like scanf's \"%f,%f\", keeping a readable x",
          "[calibration][screws_tilt][auto_screws]") {
    const auto coords = [](const char* text) {
        json section = kU1ConfigSection;
        section["screw1"] = text;
        const auto res = parse_auto_screws_tilt(kTiltedStatus, section, kScrewPitchM3Mm);
        REQUIRE(res.ok());
        return std::make_pair(res.screws[0].x_pos, res.screws[0].y_pos);
    };
    const auto unset = coords("garbage");

    struct Row {
        const char* text;
        std::optional<float> x; // nullopt: keeps the default
        std::optional<float> y;
    };
    const Row rows[] = {
        {"-15.5, 20", -15.5f, 20.0f},     {"  7,8 extra", 7.0f, 8.0f},
        {"40,", 40.0f, std::nullopt},     {"40;50", 40.0f, std::nullopt},
        {"40", 40.0f, std::nullopt},      {"x,50", std::nullopt, std::nullopt},
        {"", std::nullopt, std::nullopt},
    };
    for (const Row& r : rows) {
        CAPTURE(r.text);
        const auto [x, y] = coords(r.text);
        CHECK(x == Catch::Approx(r.x.value_or(unset.first)));
        CHECK(y == Catch::Approx(r.y.value_or(unset.second)));
    }
}
