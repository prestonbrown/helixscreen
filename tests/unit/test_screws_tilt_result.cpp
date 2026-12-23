// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "calibration_types.h"
#include "screws_tilt_dialect.h"
#include "screws_tilt_parser.h"

#include <cstdlib>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

/// Parse a block of Klipper console lines the way ScrewsTiltCollector does.
std::vector<ScrewTiltResult> parse_lines(const std::vector<std::string>& lines) {
    std::vector<ScrewTiltResult> results;
    for (const auto& line : lines) {
        ScrewTiltResult result;
        if (helix::parse_screws_tilt_line(line, result)) {
            results.push_back(result);
        }
    }
    return results;
}

/**
 * The bed from prestonbrown/helixscreen#1225, verbatim.
 *
 * Probed Z, and the exact adjustments Klipper emitted for a CW-M4 thread
 * (diff = z_base - z; front_left is the base because it is first in config
 * order). Corner-to-corner error is 0.11125 mm — 8x what the reporter reached
 * by levelling from the console — yet every screw is <= 5 minutes from the base.
 */
const std::vector<std::string> kOutOfLevelBed = {
    "// front_left (base) : x=30.0, y=30.0, z=-0.055125",
    "// front_right : x=200.0, y=30.0, z=-0.111375 : adjust CW 00:05",
    "// rear_right : x=200.0, y=200.0, z=-0.000125 : adjust CCW 00:05",
    "// rear_left : x=30.0, y=200.0, z=-0.022625 : adjust CCW 00:03",
};

/// The reporter's follow-up console run: 0.01375 mm spread, genuinely level.
const std::vector<std::string> kLevelBed = {
    "// front_left (base) : x=30.0, y=30.0, z=-0.067500",
    "// front_right : x=200.0, y=30.0, z=-0.055000 : adjust CCW 00:01",
    "// rear_right : x=200.0, y=200.0, z=-0.060000 : adjust CCW 00:01",
    "// rear_left : x=30.0, y=200.0, z=-0.068750 : adjust CW 00:00",
};

ScrewTiltResult make_screw(const std::string& name, const std::string& adjustment,
                           bool is_reference = false) {
    ScrewTiltResult r;
    r.screw_name = name;
    r.adjustment = adjustment;
    r.is_reference = is_reference;
    return r;
}

/// An AD5X bed well out of level: 0 / 84 / 229 / 174 minutes from the base.
const std::vector<std::string> kTiltedBed = {
    "// Left Near (base) : x=12.5, y=12.5, z=-3.89750",
    "// Right Near : x=202.0, y=12.5, z=-4.59750 : adjust CW 01:24",
    "// Right Far : x=202.0, y=202.0, z=-5.81000 : adjust CW 03:49",
    "// Left Far : x=12.5, y=202.0, z=-5.34750 : adjust CW 02:54",
};

const std::vector<std::string> kNearLevelBed = {
    "// Left Near (base) : x=12.5, y=12.5, z=-3.00000",
    "// Right Near : x=202.0, y=12.5, z=-3.00100 : adjust CW 00:01",
    "// Right Far : x=202.0, y=202.0, z=-3.00100 : adjust CW 00:01",
    "// Left Far : x=12.5, y=202.0, z=-3.00100 : adjust CW 00:01",
};

} // namespace

TEST_CASE("ScrewTiltResult reads an adjustment as signed arc minutes, CW positive",
          "[calibration][screws_tilt][1225]") {
    struct Row {
        const char* text;
        bool base;
        std::optional<int> minutes;
    };
    const Row rows[] = {
        {"CW 00:15", false, 15},
        {"CCW 00:05", false, -5},
        {"CCW 01:30", false, -90},
        {"CW 02:45", false, 165},
        // Klipper rounds without carrying, so a near-full turn is printed as "00:60".
        {"CCW 00:60", false, -60},
        {"  CW   1: 5 trailing", false, 65},
        {"CW 00:-5", false, -5},
        {"CW 01:15", true, 0}, // the base screw, whatever it says
        {"", false, std::nullopt},
        {"garbage", false, std::nullopt},
        {"00:05", false, std::nullopt},
        {"XW 00:05", false, std::nullopt},
        {"cw 01:30", false, std::nullopt},
        {"CW", false, std::nullopt},
        {"CW 01", false, std::nullopt},
        {"CW 01:", false, std::nullopt},
        {"CW 01-30", false, std::nullopt},
        {"CW01:30", false, std::nullopt},
        {"CW 99999999999:00", false, std::nullopt},
    };
    for (const Row& row : rows) {
        INFO("'" << row.text << "'");
        const ScrewTiltResult screw = make_screw("a", row.text, row.base);
        CHECK(screw.signed_adjustment_minutes() == row.minutes);
        CHECK(screw.adjustment_minutes() == std::abs(row.minutes.value_or(0)));
    }
}

TEST_CASE("Screw tolerance follows the configured thread pitch",
          "[calibration][screws_tilt][1225]") {
    struct Row {
        const char* thread;
        float pitch_mm;
        int tolerance_minutes; // the 0.05 mm window
    };
    const Row rows[] = {
        {"CW-M3", 0.5f, 6},
        {"CCW-M3", 0.5f, 6},
        {"CW-M4", 0.7f, 4},
        {"CCW-M4", 0.7f, 4},
        {"CW-M5", 0.8f, 4},
        {"CW-M6", 1.0f, 3},
        // Unknown or missing falls back to M3.
        {"", 0.5f, 6},
        {"CW-M8", 0.5f, 6},
        {"nonsense", 0.5f, 6},
    };
    for (const Row& row : rows) {
        INFO("'" << row.thread << "'");
        CHECK(screw_thread_pitch_mm(row.thread) == Catch::Approx(row.pitch_mm));
        CHECK(screw_level_tolerance_minutes(row.pitch_mm) == row.tolerance_minutes);
    }
    // Never an exact-match test, and no pitch means the default.
    CHECK(screw_minutes_for_mm(0.0f, kScrewPitchM6Mm) == 1);
    CHECK(screw_minutes_for_mm(kScrewLevelToleranceMm, 0.0f) ==
          screw_level_tolerance_minutes(kScrewPitchDefaultMm));
}

TEST_CASE("parse_screws_tilt_line reads Klipper console output",
          "[calibration][screws_tilt][1225]") {
    SECTION("Base screw line") {
        ScrewTiltResult r;
        REQUIRE(helix::parse_screws_tilt_line(kOutOfLevelBed[0], r));
        REQUIRE(r.screw_name == "front_left");
        REQUIRE(r.is_reference);
        REQUIRE(r.z_height == Catch::Approx(-0.055125f));
        REQUIRE(r.signed_adjustment_minutes() == 0);
    }

    SECTION("Adjusted screw line") {
        ScrewTiltResult r;
        REQUIRE(helix::parse_screws_tilt_line(kOutOfLevelBed[1], r));
        REQUIRE(r.screw_name == "front_right");
        REQUIRE_FALSE(r.is_reference);
        REQUIRE(r.x_pos == Catch::Approx(200.0f));
        REQUIRE(r.y_pos == Catch::Approx(30.0f));
        REQUIRE(r.z_height == Catch::Approx(-0.111375f));
        REQUIRE(r.adjustment_minutes() == 5);
    }

    SECTION("Non-screw console chatter is rejected") {
        ScrewTiltResult r;
        REQUIRE_FALSE(helix::parse_screws_tilt_line("ok", r));
        REQUIRE_FALSE(helix::parse_screws_tilt_line("// Klipper state: Ready", r));
    }

    SECTION("A macro's action:prompt line is not a screw") {
        // COSMOS's SCREWS_TILT_CALCULATE wrapper narrates its own measurement
        // through a prompt dialog while Klipper's result lines arrive.
        ScrewTiltResult r;
        REQUIRE_FALSE(helix::parse_screws_tilt_line(
            "// action:prompt_text Front right screw : x=231.0, y=24.0, z=0.000 : adjust CW 02:16",
            r));
        REQUIRE_FALSE(helix::parse_screws_tilt_line("//action:prompt_begin Manual Leveling", r));
    }
}

TEST_CASE("evaluate_screw_level judges the spread, not each screw's magnitude",
          "[calibration][screws_tilt][1225]") {
    const auto screws = [](const char* a, const char* b, const char* c) {
        return std::vector<ScrewTiltResult>{
            make_screw("front_left", "", true), make_screw("front_right", a),
            make_screw("rear_right", b), make_screw("rear_left", c)};
    };
    struct Row {
        const char* name;
        std::vector<ScrewTiltResult> results;
        float pitch_mm;
        int spread_minutes;
        ScrewLevelVerdict verdict;
        int tolerance_minutes;
    };
    constexpr auto kLevel = ScrewLevelVerdict::LEVEL;
    constexpr auto kAdjust = ScrewLevelVerdict::NEEDS_ADJUSTMENT;
    const Row rows[] = {
        // +5 and -5 about a mid-range base: 10 minutes corner to corner.
        {"#1225 bed, M4", parse_lines(kOutOfLevelBed), kScrewPitchM4Mm, 10, kAdjust, 4},
        {"#1225 bed, M3", parse_lines(kOutOfLevelBed), kScrewPitchM3Mm, 10, kAdjust, 6},
        // Each screw is inside the window of the base, the outer two are not of each other.
        {"opposite signs", screws("CW 00:06", "CCW 00:06", "CW 00:00"), kScrewPitchM3Mm, 12,
         kAdjust, 6},
        {"just past the window", screws("CW 00:04", "CCW 00:04", "CW 00:00"), kScrewPitchM3Mm, 8,
         kAdjust, 6},
        {"level bed", parse_lines(kLevelBed), kScrewPitchM4Mm, 1, kLevel, 4},
        {"level, one side of the base", screws("CW 00:02", "CW 00:03", "CW 00:01"), kScrewPitchM3Mm,
         3, kLevel, 6},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        REQUIRE(row.results.size() == 4);
        const ScrewLevelReport report = evaluate_screw_level(row.results, row.pitch_mm);
        CHECK(report.spread_minutes == row.spread_minutes);
        CHECK(report.verdict == row.verdict);
        CHECK(report.is_level() == (row.verdict == kLevel));
        CHECK(report.tolerance_minutes == row.tolerance_minutes);
        // The checkmarks never disagree with the banner.
        bool all_in_spec = true;
        for (bool ok : report.in_spec) {
            all_in_spec = all_in_spec && ok;
        }
        CHECK(all_in_spec == (row.verdict == kLevel));
    }

    // The worst screw is the one furthest from the level plane.
    const auto report = evaluate_screw_level(screws("CW 00:10", "CCW 00:40", "CW 00:02"));
    CHECK(report.worst_index == 2);
    CHECK_FALSE(report.in_spec[2]);
}

TEST_CASE("evaluate_screw_level fails loudly instead of reading as level",
          "[calibration][screws_tilt][1225]") {
    struct Row {
        const char* name;
        std::vector<ScrewTiltResult> results;
    };
    const Row rows[] = {
        {"malformed adjustment",
         {make_screw("front_left", "", true), make_screw("rear_right", "adjust me")}},
        {"missing adjustment", {make_screw("front_left", "", true), make_screw("rear_right", "")}},
        {"line cut off before its adjustment",
         parse_lines({"// front_left (base) : x=30.0, y=30.0, z=-0.055125",
                      "// rear_right : x=200.0, y=30.0, z=-0.111375"})},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        REQUIRE(row.results.size() == 2);
        const ScrewLevelReport report = evaluate_screw_level(row.results);
        CHECK(report.verdict == ScrewLevelVerdict::PARSE_ERROR);
        CHECK_FALSE(report.is_level());
        CHECK(report.parse_error.find("rear_right") != std::string::npos);
    }
    CHECK_FALSE(evaluate_screw_level({}).is_level());
}

TEST_CASE("ScrewTiltResult::friendly_adjustment takes the verb from the corner's height",
          "[calibration][screws_tilt]") {
    // A QIDI bed, Klipper's default CW-M3 thread. Klipper's CW raises a corner,
    // which on a spring-mounted bed is loosening the screw.
    const std::vector<ScrewTiltResult> screws = parse_lines({
        "// front left screw (base) : x=30.0, y=30.0, z=-0.02265",
        "// front right screw : x=240.0, y=30.0, z=0.00841 : adjust CCW 00:03",
        "// rear right screw : x=240.0, y=240.0, z=-0.02877 : adjust CW 00:01",
        "// rear left screw : x=30.0, y=240.0, z=-0.06507 : adjust CW 00:04",
    });
    const std::optional<float> ref_z = reference_screw_z(screws);
    REQUIRE(ref_z);
    REQUIRE(*ref_z == Catch::Approx(-0.02265f));
    ScrewTiltResult far_low = make_screw("a", "CW 02:30");
    far_low.z_height = -1.0f;
    CHECK_FALSE(reference_screw_z({far_low}).has_value());

    struct Row {
        const char* name;
        ScrewTiltResult screw;
        bool in_spec;
        std::optional<float> reference_z;
        const char* text;
    };
    const Row rows[] = {
        {"above the reference", screws[1], false, ref_z, "Tighten 1/8 turn"},
        {"below the reference", screws[3], false, ref_z, "Loosen 1/8 turn"},
        {"in spec", screws[2], true, ref_z, "Level"},
        {"the reference", screws[0], false, ref_z, "Reference"},
        {"no reference height", screws[3], false, std::nullopt, "CW 00:04"},
        {"multi-turn", far_low, false, 0.0f, "Loosen 3 turns"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(row.screw.friendly_adjustment(row.in_spec, row.reference_z) == row.text);
    }
}

/**
 * The reference screw carries no adjustment, so the user must never be told to
 * turn it. `in_spec` alone cannot answer that: evaluate_screw_level() measures
 * every screw against the MIDPOINT of the spread, not against zero, so the base
 * lands out of spec whenever the tilt runs mostly one way.
 *
 * Verbatim from the AD5X rig (ZMOD 1.7.2) at 01:45:59. In minutes the screws are
 * 0 / 84 / 229 / 174, so highest=229 lowest=0 and the base scores
 * |2*0 - 229| = 229 against a single-digit-minute tolerance. It ties the WORST
 * screw. A level bed cannot reproduce this - every screw is in spec then.
 */
// The base screw carries no adjustment, so it is never drawn as turnable, even though in_spec
// measures it against the midpoint of the spread and can fail it.
TEST_CASE("The reference screw is settled even when out of spec, others only when in spec",
          "[calibration][screws_tilt]") {
    const std::vector<ScrewTiltResult> tilted = parse_lines(kTiltedBed);
    const std::vector<ScrewTiltResult> near_level = parse_lines(kNearLevelBed);
    struct Row {
        const char* name;
        const std::vector<ScrewTiltResult>& screws;
        size_t index;
        bool in_spec;
        bool settled;
    };
    const Row rows[] = {
        {"base, out of spec", tilted, 0, false, true},
        {"needs a turn", tilted, 2, false, false},
        {"inside the window", near_level, 1, true, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const ScrewLevelReport report = evaluate_screw_level(row.screws);
        CHECK(report.in_spec[row.index] == row.in_spec);
        CHECK(screw_is_settled(row.screws[row.index], report.in_spec[row.index]) == row.settled);
    }
}

// Re-centring hint: move the base screw instead of everything else.
TEST_CASE("Re-centring is suggested only when the base screw is the lone outlier",
          "[calibration][screws_tilt]") {
    // The base, then the three other screws all off by the same amount.
    const auto bed = [](const char* z, const char* adjustment) {
        std::vector<std::string> lines = {"// Left Near (base) : x=12.5, y=12.5, z=-3.00000"};
        for (const char* name : {"Right Near", "Right Far", "Left Far"}) {
            lines.push_back(std::string("// ") + name + " : x=12.5, y=12.5, z=" + z + " : adjust " +
                            adjustment);
        }
        return lines;
    };
    struct Row {
        const char* name;
        std::vector<std::string> lines;
        bool available;
        int base_minutes;
        bool tighten;
    };
    const Row rows[] = {
        // One turn of the base does the job of turning all three, the opposite way.
        {"base high", bed("-4.25000", "CW 02:30"), true, -150, true},
        {"base low", bed("-1.75000", "CCW 02:30"), true, 150, false},
        {"under one turn", bed("-3.25000", "CW 00:50"), false, 0, false},
        {"level bed", kNearLevelBed, false, 0, false},
        // Re-centring would still leave three screws to move.
        {"the others disagree", kTiltedBed, false, 0, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const std::vector<ScrewTiltResult> screws = parse_lines(row.lines);
        const ScrewRecenterHint hint =
            suggest_screw_recentering(screws, evaluate_screw_level(screws));
        REQUIRE(hint.available == row.available);
        if (row.available) {
            CHECK(hint.screw_index == 0);
            CHECK(hint.replaces == 3);
            CHECK(hint.signed_minutes == row.base_minutes);
            CHECK(hint.tighten == row.tighten);
        }
    }
}

TEST_CASE("config_screw_count counts the screwN entries of a settings section",
          "[calibration][screws_tilt]") {
    const auto settings = nlohmann::json::parse(R"({
        "screw1": [30.0, 30.0], "screw1_name": "front left",
        "screw2": [200.0, 30.0], "screw2_name": "front right",
        "screw3": [200.0, 200.0],
        "screw_thread": "CW-M4", "screw_factor": 1.0, "speed": 50.0
    })",
                                                nullptr, false);
    REQUIRE(settings.is_object());
    CHECK(helix::screws_tilt::config_screw_count(settings) == 3);
    CHECK(helix::screws_tilt::config_screw_count(nlohmann::json::object()) == 0);
    CHECK(helix::screws_tilt::config_screw_count(nlohmann::json::array({1, 2})) == 0);
}
