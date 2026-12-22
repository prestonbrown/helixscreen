// SPDX-License-Identifier: GPL-3.0-or-later
#include "bed_mesh_probe_time.h"
#include "calibration_catalog.h"
#include "pa_tuning.h"
#include "printer_detector.h"
#include "printer_profile_state.h"
#include "probe_sensor_types.h"

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;
using helix::ZOffsetCalibrationStrategy;

namespace {

std::vector<std::string> ids(const std::vector<StepInfo>& steps) {
    std::vector<std::string> out;
    for (const auto& s : steps) {
        out.emplace_back(s.id);
    }
    return out;
}

const StepInfo* step_named(const std::vector<StepInfo>& steps, const std::string& id) {
    for (const auto& s : steps) {
        if (id == s.id) {
            return &s;
        }
    }
    return nullptr;
}

/// A K2 Plus on Jacobean firmware: its firmware routines (motors, belts, cutter, probe
/// scan), its PRTouch probe, an accelerometer, measured pressure advance, corexy.
CatalogInputs k2_jacobean() {
    CatalogInputs in;
    in.has_probe = true;
    in.has_bed_mesh = true;
    in.has_accelerometer = true;
    in.routines = {"motor_calibration", "extruder_calibration", "belt_tension", "cutter",
                   "probe_scan_calibration"};
    in.has_pa_cal = true;
    in.supports_belt_compare = true;
    in.z_strategy = ZOffsetCalibrationStrategy::PROBE_CALIBRATE;
    in.nozzle_contact_probe = true;
    in.probe_sets_nozzle_height = true;
    in.tier_overrides = tier_overrides_from(
        PrinterDetector::get_calibration_step_tiers("Creality K2 Plus (Jacobean firmware)"));
    return in;
}

} // namespace

TEST_CASE("a printer with no calibration hardware still offers its heaters and print tuners",
          "[calibration_catalog]") {
    CHECK(ids(applicable_steps(CatalogInputs{})) ==
          std::vector<std::string>{"heaters", "pa_tuning", "first_layer_coach"});
}

TEST_CASE("the Z offset step is offered for a probe or an endstop strategy, not firmware-managed",
          "[calibration_catalog]") {
    struct Case {
        bool has_probe;
        ZOffsetCalibrationStrategy strategy;
        bool offered;
    };
    const Case cases[] = {
        {false, ZOffsetCalibrationStrategy::PROBE_CALIBRATE, false},
        {false, ZOffsetCalibrationStrategy::ENDSTOP, true},
        {false, ZOffsetCalibrationStrategy::FIRMWARE_MANAGED, false},
        {true, ZOffsetCalibrationStrategy::ENDSTOP, true},
        {true, ZOffsetCalibrationStrategy::FIRMWARE_MANAGED, true},
    };
    for (const auto& c : cases) {
        CAPTURE(c.has_probe, static_cast<int>(c.strategy));
        CatalogInputs in;
        in.has_probe = c.has_probe;
        in.z_strategy = c.strategy;
        CHECK((step_named(applicable_steps(in), "z_offset") != nullptr) == c.offered);
    }
    // Per-head offsets refuse only the strategy that ends in an absolute
    // SET_GCODE_OFFSET; probe and endstop results are not re-applied per head.
    CatalogInputs per_head;
    per_head.has_probe = true;
    per_head.z_offset_reapplied_per_head = true;
    per_head.z_strategy = ZOffsetCalibrationStrategy::FIRMWARE_MANAGED;
    CHECK(step_named(applicable_steps(per_head), "z_offset") == nullptr);
    per_head.z_strategy = ZOffsetCalibrationStrategy::PROBE_CALIBRATE;
    CHECK(step_named(applicable_steps(per_head), "z_offset") != nullptr);
    per_head.has_probe = false;
    per_head.z_strategy = ZOffsetCalibrationStrategy::ENDSTOP;
    CHECK(step_named(applicable_steps(per_head), "z_offset") != nullptr);
}

TEST_CASE("each step appears only with the capability that runs it", "[calibration_catalog]") {
    struct Case {
        void (*enable)(CatalogInputs&);
        const char* id;
    };
    const Case cases[] = {
        {[](CatalogInputs& in) { in.routines = {"belt_tension"}; }, "belt_tension"},
        {[](CatalogInputs& in) { in.routines = {"cutter"}; }, "cutter"},
        {[](CatalogInputs& in) { in.routines = {"motor_calibration"}; }, "motor_calibration"},
        {[](CatalogInputs& in) { in.has_probe = true; }, "z_offset"},
        {[](CatalogInputs& in) { in.has_bed_mesh = true; }, "bed_mesh"},
        {[](CatalogInputs& in) { in.has_pa_cal = true; }, "pressure_advance"},
        {[](CatalogInputs& in) { in.has_screws_tilt = true; }, "bed_screws"},
        {[](CatalogInputs& in) { in.has_tool_offset_cal = true; }, "tool_offsets"},
        {[](CatalogInputs& in) { in.has_stepper_resonance_cal = true; }, "vertical_artifact"},
        {[](CatalogInputs& in) { in.supports_ripple_check = true; }, "vibration_check"},
        {[](CatalogInputs& in) { in.has_tip_forming_tuning = true; }, "tip_forming"},
        {[](CatalogInputs& in) { in.has_extruder_drive = true; }, "rotation_distance"},
        {[](CatalogInputs& in) { in.skew_ring_fits = true; }, "skew_ring"},
    };
    for (const auto& c : cases) {
        CAPTURE(c.id);
        CatalogInputs in;
        CHECK(step_named(applicable_steps(in), c.id) == nullptr);
        c.enable(in);
        CHECK(step_named(applicable_steps(in), c.id) != nullptr);
    }
}

TEST_CASE("input shaping needs an accelerometer; belt compare also needs belt-path kinematics",
          "[calibration_catalog]") {
    CatalogInputs in;
    in.supports_belt_compare = true;
    CHECK(step_named(applicable_steps(in), "input_shaper") == nullptr);
    CHECK(step_named(applicable_steps(in), "belt_compare") == nullptr);
    in.has_accelerometer = true;
    CHECK(step_named(applicable_steps(in), "input_shaper") != nullptr);
    CHECK(step_named(applicable_steps(in), "belt_compare") != nullptr);
    in.supports_belt_compare = false;
    CHECK(step_named(applicable_steps(in), "input_shaper") != nullptr);
    CHECK(step_named(applicable_steps(in), "belt_compare") == nullptr);
}

TEST_CASE("Z offset steps aside where another routine owns the Z offset", "[calibration_catalog]") {
    CatalogInputs in;
    in.has_probe = true;
    REQUIRE(step_named(applicable_steps(in), "z_offset") != nullptr);

    in.z_offset_reapplied_per_head = true;
    in.z_strategy = ZOffsetCalibrationStrategy::FIRMWARE_MANAGED;
    CHECK(step_named(applicable_steps(in), "z_offset") == nullptr);
    in.z_offset_reapplied_per_head = false;
    in.z_strategy = ZOffsetCalibrationStrategy{};

    in.probe_sets_nozzle_height = true;
    CHECK(step_named(applicable_steps(in), "z_offset") == nullptr);
    in.probe_sets_nozzle_height = false;

    // Both halves are needed: tool offset calibration alone keeps the paper test.
    in.has_tool_offset_cal = true;
    CHECK(step_named(applicable_steps(in), "z_offset") != nullptr);
    in.hide_manual_z_calibration = true;
    CHECK(step_named(applicable_steps(in), "z_offset") == nullptr);
    in.has_tool_offset_cal = false;
    CHECK(step_named(applicable_steps(in), "z_offset") != nullptr);
}

TEST_CASE("Z offset asks for paper and hands only for a paper test", "[calibration_catalog]") {
    struct Case {
        ZOffsetCalibrationStrategy strategy;
        bool contact;
        bool paper;
    };
    const Case cases[] = {
        {ZOffsetCalibrationStrategy::PROBE_CALIBRATE, false, true},
        {ZOffsetCalibrationStrategy::ENDSTOP, false, true},
        {ZOffsetCalibrationStrategy::FIRMWARE_MANAGED, false, false},
        {ZOffsetCalibrationStrategy::PROBE_CALIBRATE, true, false},
        {ZOffsetCalibrationStrategy::ENDSTOP, true, false},
    };
    for (const auto& c : cases) {
        CAPTURE(static_cast<int>(c.strategy), c.contact);
        CatalogInputs in;
        in.has_probe = true;
        in.z_strategy = c.strategy;
        in.nozzle_contact_probe = c.contact;
        const auto steps = applicable_steps(in);
        const StepInfo* z = step_named(steps, "z_offset");
        REQUIRE(z != nullptr);
        CHECK(z->needs_hands == c.paper);
        CHECK(((z->prereqs & kPrereqPaper) != 0) == c.paper);
        CHECK(((prerequisites_for(steps) & kPrereqPaper) != 0) == c.paper);
    }
}

TEST_CASE("only probes that touch with the nozzle skip the paper test", "[calibration_catalog]") {
    using helix::sensors::probe_contacts_nozzle;
    using helix::sensors::ProbeSensorType;
    CHECK(probe_contacts_nozzle(ProbeSensorType::TAP));
    CHECK(probe_contacts_nozzle(ProbeSensorType::SMART_EFFECTOR));
    CHECK(probe_contacts_nozzle(ProbeSensorType::PRTOUCH_V2));
    CHECK(probe_contacts_nozzle(ProbeSensorType::LOADCELL));
    CHECK_FALSE(probe_contacts_nozzle(ProbeSensorType::STANDARD));
    CHECK_FALSE(probe_contacts_nozzle(ProbeSensorType::BLTOUCH));
    CHECK_FALSE(probe_contacts_nozzle(ProbeSensorType::KLICKY));
    CHECK_FALSE(probe_contacts_nozzle(ProbeSensorType::EDDY_CURRENT));
    CHECK_FALSE(probe_contacts_nozzle(ProbeSensorType::CARTOGRAPHER));
    CHECK_FALSE(probe_contacts_nozzle(ProbeSensorType::BEACON));
    CHECK(probe_contacts_nozzle(ProbeSensorType::PRTOUCH_V3));
}

TEST_CASE("only Creality's probes set the nozzle height themselves", "[calibration_catalog]") {
    using helix::sensors::probe_sets_nozzle_height;
    using helix::sensors::probe_type_from_string;
    using helix::sensors::ProbeSensorType;
    // The database names the K2's probe by this id.
    CHECK(probe_type_from_string("prtouch_v3") == ProbeSensorType::PRTOUCH_V3);
    CHECK(probe_sets_nozzle_height(ProbeSensorType::PRTOUCH_V2));
    CHECK(probe_sets_nozzle_height(ProbeSensorType::PRTOUCH_V3));
    // Tap and a load cell still need PROBE_CALIBRATE to find the trigger offset.
    CHECK_FALSE(probe_sets_nozzle_height(ProbeSensorType::TAP));
    CHECK_FALSE(probe_sets_nozzle_height(ProbeSensorType::LOADCELL));
    CHECK_FALSE(probe_sets_nozzle_height(ProbeSensorType::STANDARD));
}

TEST_CASE("every step runs in the fixed order", "[calibration_catalog]") {
    CatalogInputs in;
    in.has_probe = true;
    in.has_bed_mesh = true;
    in.has_accelerometer = true;
    in.routines = {"motor_calibration", "extruder_calibration", "belt_tension", "cutter",
                   "probe_scan_calibration"};
    in.has_pa_cal = true;
    in.has_tool_offset_cal = true;
    in.has_screws_tilt = true;
    in.has_stepper_resonance_cal = true;
    in.supports_belt_compare = true;
    in.supports_ripple_check = true;
    in.has_tip_forming_tuning = true;
    in.has_extruder_drive = true;
    in.skew_ring_fits = true;
    const auto steps = applicable_steps(in);
    CHECK(ids(steps) == std::vector<std::string>{"motor_calibration",
                                                 "extruder_calibration",
                                                 "belt_tension",
                                                 "cutter",
                                                 "probe_scan_calibration",
                                                 "z_offset",
                                                 "heaters",
                                                 "bed_mesh",
                                                 "input_shaper",
                                                 "pressure_advance",
                                                 "belt_compare",
                                                 "bed_screws",
                                                 "tool_offsets",
                                                 "vertical_artifact",
                                                 "pa_tuning",
                                                 "first_layer_coach",
                                                 "vibration_check",
                                                 "tip_forming",
                                                 "rotation_distance",
                                                 "skew_ring"});
    for (size_t i = 1; i < steps.size(); ++i) {
        CHECK(steps[i - 1].order < steps[i].order);
    }
}

TEST_CASE("the K2 Plus on Jacobean firmware gets its database tiers", "[calibration_catalog]") {
    const auto steps = applicable_steps(k2_jacobean());
    CHECK(ids(steps) == std::vector<std::string>{
                            "motor_calibration", "extruder_calibration", "belt_tension", "cutter",
                            "probe_scan_calibration", "heaters", "bed_mesh", "input_shaper",
                            "pressure_advance", "belt_compare", "pa_tuning", "first_layer_coach"});
    const auto tier = [&](const char* id) {
        const StepInfo* s = step_named(steps, id);
        REQUIRE(s != nullptr);
        return s->tier;
    };
    CHECK(tier("cutter") == Tier::Required);
    CHECK(tier("heaters") == Tier::Required);
    CHECK(tier("bed_mesh") == Tier::Required);
    CHECK(tier("belt_tension") == Tier::Recommended);
    CHECK(tier("input_shaper") == Tier::Recommended);
    CHECK(tier("pressure_advance") == Tier::Optional);
    // Not named in its database entry: the default tier.
    CHECK(tier("belt_compare") == Tier::Optional);
    // PRTouch sets the nozzle height: no Z offset step, so no paper.
    CHECK((prerequisites_for(steps) & kPrereqPaper) == 0);
}

TEST_CASE("Heaters is optional once every heater it tunes has tuning in the config",
          "[calibration_catalog]") {
    CatalogInputs in = k2_jacobean();
    in.has_heated_bed = true;
    in.nozzle_tuned = true;
    in.bed_tuned = true;
    const auto steps = applicable_steps(in);
    const StepInfo* heaters = step_named(steps, "heaters");
    REQUIRE(heaters != nullptr);
    // Over the database's Required: tuning that works needs no new run.
    CHECK(heaters->tier == Tier::Optional);
    // The bed is the owner's choice, left out until picked.
    CHECK(heaters->bed == BedTuning::Optional);
    CHECK_FALSE(heaters->tunes_bed);

    SECTION("a printer without a heated bed needs only its nozzle tuned") {
        in.has_heated_bed = false;
        in.bed_tuned = false;
        const auto bedless = applicable_steps(in);
        CHECK(step_named(bedless, "heaters")->tier == Tier::Optional);
        CHECK(step_named(bedless, "heaters")->bed == BedTuning::None);
        CHECK_FALSE(step_named(bedless, "heaters")->tunes_bed);
    }
}

TEST_CASE("a heater with no tuning keeps Heaters at its tier, and an untuned bed is required",
          "[calibration_catalog]") {
    CatalogInputs in = k2_jacobean();
    in.has_heated_bed = true;

    SECTION("an untuned bed") {
        in.nozzle_tuned = true;
        const auto steps = applicable_steps(in);
        const StepInfo* heaters = step_named(steps, "heaters");
        CHECK(heaters->tier == Tier::Required);
        CHECK(heaters->bed == BedTuning::Required);
        CHECK(heaters->tunes_bed);
    }
    SECTION("an untuned nozzle leaves a tuned bed to the owner") {
        in.bed_tuned = true;
        const auto steps = applicable_steps(in);
        const StepInfo* heaters = step_named(steps, "heaters");
        CHECK(heaters->tier == Tier::Required);
        CHECK(heaters->bed == BedTuning::Optional);
        CHECK_FALSE(heaters->tunes_bed);
    }
    SECTION("no database tier: the default") {
        in.tier_overrides.clear();
        in.bed_tuned = true;
        CHECK(step_named(applicable_steps(in), "heaters")->tier == Tier::Recommended);
    }
}

TEST_CASE("the Heaters step counts the bed's minutes only while it tunes the bed",
          "[calibration_catalog]") {
    const HeaterPricing nozzle{46.0f, 0.25f, false, false, true};
    const HeaterPricing bed{70.0f, 2.0f, true, false, true};
    const int nozzle_only = heaters_step_minutes({nozzle});
    const int both = heaters_step_minutes({nozzle, bed});
    REQUIRE(both > nozzle_only);

    StepInfo step;
    step.kind = StepKind::Heaters;
    step.bed = BedTuning::Optional;
    price_heaters_step(step, {nozzle, bed});
    CHECK(step.minutes == nozzle_only);
    CHECK(step.bed_minutes == both - nozzle_only);

    step.bed = BedTuning::Required;
    step.tunes_bed = true;
    price_heaters_step(step, {nozzle, bed});
    CHECK(step.minutes == both);
}

TEST_CASE("a printer without database tiers gets the defaults", "[calibration_catalog]") {
    CHECK(PrinterDetector::get_calibration_step_tiers("Some Random Printer").empty());
    CatalogInputs in;
    in.routines = {"cutter"};
    const auto steps = applicable_steps(in);
    REQUIRE(step_named(steps, "cutter") != nullptr);
    CHECK(step_named(steps, "cutter")->tier == Tier::Recommended);
    CHECK(step_named(steps, "heaters")->tier == Tier::Recommended);
    CHECK(step_named(steps, "pa_tuning")->tier == Tier::OnRequest);
}

TEST_CASE("database tier entries with an unknown step or tier are dropped",
          "[calibration_catalog]") {
    const auto overrides = tier_overrides_from({{"cutter", "required"},
                                                {"cutter_typo", "required"},
                                                {"heaters", "mandatory"},
                                                {"bed_mesh", "on_request"}});
    REQUIRE(overrides.size() == 2);
    CHECK(overrides[0] == TierOverride{"cutter", Tier::Required});
    CHECK(overrides[1] == TierOverride{"bed_mesh", Tier::OnRequest});

    // A tier for a step the printer lacks does not make the step appear.
    CatalogInputs in;
    in.tier_overrides = overrides;
    CHECK(step_named(applicable_steps(in), "cutter") == nullptr);
}

TEST_CASE("tiers parse from their database spelling only", "[calibration_catalog]") {
    CHECK(parse_tier("required") == Tier::Required);
    CHECK(parse_tier("recommended") == Tier::Recommended);
    CHECK(parse_tier("optional") == Tier::Optional);
    CHECK(parse_tier("on_request") == Tier::OnRequest);
    CHECK_FALSE(parse_tier("Required").has_value());
    CHECK_FALSE(parse_tier("").has_value());
    CHECK_FALSE(parse_tier("on request").has_value());
}

TEST_CASE("prerequisites are the union of the steps' and time totals add up",
          "[calibration_catalog]") {
    StepInfo a;
    a.minutes = 5;
    a.needs_hands = true;
    a.prereqs = kPrereqBedClear | kPrereqPaper;
    StepInfo b;
    b.minutes = 7;
    b.prereqs = kPrereqBedClear | kPrereqAccelerometer;
    StepInfo c;
    c.minutes = 3;
    c.needs_hands = true;
    c.prereqs = kPrereqFilamentLoaded;
    const std::vector<StepInfo> steps{a, b, c};
    CHECK(prerequisites_for(steps) ==
          (kPrereqBedClear | kPrereqPaper | kPrereqAccelerometer | kPrereqFilamentLoaded));
    CHECK(total_minutes(steps) == 15);
    CHECK(hands_on_minutes(steps) == 8);
    CHECK(prerequisites_for({}) == kPrereqNone);
    CHECK(total_minutes({}) == 0);
}

TEST_CASE("a step the owner only judges counts its judging as hands-on, not the whole step",
          "[calibration_catalog][pa_tuner][pa_time]") {
    StepInfo walk;
    walk.minutes = 7;
    StepInfo judged;
    judged.minutes = 30;
    judged.needs_hands = true;
    judged.hands_minutes = 2;
    StepInfo paper;
    paper.minutes = 5;
    paper.needs_hands = true;
    CHECK(step_hands_minutes(judged) == 2);
    CHECK(step_hands_minutes(paper) == 5);
    CHECK(step_hands_minutes(walk) == 0);
    CHECK(hands_on_minutes({walk, judged, paper}) == 7);
    CHECK(total_minutes({walk, judged, paper}) == 42);
}

TEST_CASE("the first-layer coach in the catalog needs the owner for the whole print",
          "[calibration_catalog][first_layer_coach]") {
    const auto steps = applicable_steps(CatalogInputs{});
    const StepInfo* coach = step_named(steps, "first_layer_coach");
    REQUIRE(coach != nullptr);
    CHECK(coach->tier == Tier::OnRequest);
    CHECK(coach->needs_hands);
    // Only the heating and homing is walk-away; the strips are watched.
    CHECK(coach->minutes - step_hands_minutes(*coach) == kPaTowerHeatHomeMinutes);
    CHECK(step_hands_minutes(*coach) > 10);
}

TEST_CASE("pressure advance tuning in the catalog is mostly walk-away",
          "[calibration_catalog][pa_tuner][pa_time]") {
    const auto steps = applicable_steps(CatalogInputs{});
    const StepInfo* pa = step_named(steps, "pa_tuning");
    REQUIRE(pa != nullptr);
    CHECK(pa->needs_hands);
    const int hands = step_hands_minutes(*pa);
    CHECK(hands > 0);
    CHECK(hands < pa->minutes - hands);
    // The tower's own estimate, not a fixed guess.
    CHECK(pa->minutes ==
          linear_pa_tower_estimate(helix::pa::estimate_print_seconds(helix::pa::TestPrintParams{}))
              .total_minutes());
}

TEST_CASE("tuner time estimates scale with the towers and split printing from judging",
          "[calibration_catalog][pa_tuner][pa_time]") {
    const TimeEstimate one = firmware_pa_tower_estimate();
    CHECK(one.walk_away_minutes >= 30);
    CHECK(one.hands_minutes > 0);
    CHECK(one.hands_minutes < one.walk_away_minutes);

    // Direct drive prints three towers, bowden four: about 1h40 and 2h15.
    const TimeEstimate dd = nonlinear_pa_run_estimate(3);
    CHECK(dd.walk_away_minutes == 3 * one.walk_away_minutes);
    CHECK(dd.hands_minutes == 3 * one.hands_minutes);
    CHECK(dd.total_minutes() >= 95);
    CHECK(dd.total_minutes() <= 110);
    CHECK(nonlinear_pa_run_estimate(4).total_minutes() == 4 * one.total_minutes());
    CHECK(nonlinear_pa_run_estimate(0).total_minutes() == 0);

    // A part minute of printing rounds up.
    const TimeEstimate lin = linear_pa_tower_estimate(10 * 60 + 1);
    CHECK(lin.walk_away_minutes == 11 + kPaTowerHeatHomeMinutes);
    CHECK(lin.hands_minutes == kPaTowerJudgeMinutes);
}

TEST_CASE("the Calibration screen lists its tiles in the catalog's run order",
          "[calibration_catalog]") {
    std::ifstream f("ui_xml/calibration_hub_overlay.xml");
    REQUIRE(f.good());
    std::stringstream buf;
    buf << f.rdbuf();
    const std::string xml = buf.str();
    // Each tile's step id, in document order.
    std::vector<std::string> tiles;
    const std::string tag = "<calibration_hub_tile";
    for (size_t at = xml.find(tag); at != std::string::npos; at = xml.find(tag, at + 1)) {
        const size_t end = xml.find("/>", at);
        const size_t step = xml.find(" step=\"", at);
        REQUIRE(step < end);
        const size_t open = step + 7;
        tiles.push_back(xml.substr(open, xml.find('"', open) - open));
    }
    const auto& ids = all_step_ids();
    CHECK(tiles == std::vector<std::string>(ids.begin(), ids.end()));
}

TEST_CASE("the guided run prices the bed mesh from the probe and grid, like the bed mesh screen",
          "[calibration][bed_mesh]") {
    const auto mesh_minutes = [](bool scanning, int points) {
        CatalogInputs in;
        in.has_probe = true;
        in.has_bed_mesh = true;
        in.scanning_probe = scanning;
        in.mesh_points = points;
        for (const auto& step : applicable_steps(in)) {
            if (step.kind == StepKind::BedMesh) {
                return step.minutes;
            }
        }
        return -1;
    };
    CHECK(mesh_minutes(true, 81) == helix::bed_mesh::kScanningMeshMinutes);
    CHECK(mesh_minutes(false, 25) == helix::bed_mesh::probing_minutes(false, 25));
    CHECK(mesh_minutes(false, 81) > mesh_minutes(false, 25));
}
