// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "calibration_types.h"
#include "screws_tilt_dialect.h"
#include "screws_tilt_parser.h"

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
