// SPDX-License-Identifier: GPL-3.0-or-later

// Every purge or prime extrusion HelixScreen writes itself stays within the
// material's max volumetric flow: the prime line, the Filament panel's purge,
// a mount-to-feed load, and the AD5X runout purge.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_material_flow.h"
#include "../test_helpers/toolchanger_mount_feed_fixtures.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "filament_op_router.h"
#include "first_layer_coach.h"
#include "max_flow.h"
#include "mount_feed_sequence.h"
#include "pa_tuning.h"
#include "tuning_test_print.h"

#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
namespace mf = helix::mount_feed;

namespace {

// 1.75 mm filament: 2.405 mm² of cross-section.
constexpr float kDiameter = 1.75f;

const tuning::PrintArea kBed{0.0f, 200.0f, 0.0f, 200.0f};

std::string prime_extrusion(float max_flow_mm3_s) {
    for (const auto& l :
         tuning::prime_line_lines(kBed, 0.2f, 0.45, kDiameter, max_flow_mm3_s, 1.0)) {
        if (l.find(" E") != std::string::npos && l.find("E-") == std::string::npos &&
            l.find(" X") != std::string::npos) {
            return l;
        }
    }
    return {};
}

/// Filament of every line drawn; retractions left out.
double line_filament(const std::string& gcode) {
    double sum = 0.0;
    std::istringstream in(gcode);
    for (std::string l; std::getline(in, l);) {
        const auto e = l.find(" E");
        if (l.rfind("G1 X", 0) == 0 && e != std::string::npos) {
            sum += std::stod(l.substr(e + 2));
        }
    }
    return sum;
}

} // namespace

TEST_CASE("The generated test prints and their prime line extrude at the flow", "[purge_flow]") {
    pa::TestPrintParams tower;
    coach::PrintParams strips;
    const auto layout = coach::fit_strips(strips);
    REQUIRE(layout);
    const double tower_full = line_filament(pa::generate_test_gcode(tower));
    const double strips_full = line_filament(coach::generate_gcode(strips, *layout));
    tower.flow_ratio = strips.flow_ratio = 0.5;
    CHECK(line_filament(pa::generate_test_gcode(tower)) ==
          Catch::Approx(tower_full / 2).epsilon(0.001));
    CHECK(line_filament(coach::generate_gcode(strips, *layout)) ==
          Catch::Approx(strips_full / 2).epsilon(0.001));
}

TEST_CASE("The Filament purge slows to a low limit and keeps its speed otherwise", "[purge_flow]") {
    // PLA at a 6 mm³/s limit.
    CHECK(ui::filament_purge_fallback_gcode(nullptr, 6.0f, kDiameter) == "M83\nG1 E50 F149");
    // A limit above the 10 mm/s purge's 24 mm³/s leaves today's speed.
    CHECK(ui::filament_purge_fallback_gcode(nullptr, 30.0f, kDiameter) == "M83\nG1 E50 F600");
    // Unknown material.
    CHECK(ui::filament_purge_fallback_gcode(nullptr, 0.0f, kDiameter) == "M83\nG1 E50 F600");
}

TEST_CASE("The prime line slows to a low limit and keeps its speed otherwise", "[purge_flow]") {
    // 0.2 mm x 0.675 mm line: 20 mm/s is 2.7 mm³/s.
    CHECK(prime_extrusion(0.0f).find(" F1200") != std::string::npos);
    CHECK(prime_extrusion(5.0f).find(" F1200") != std::string::npos);
    // 1.35 mm³/s allows 10 mm/s.
    CHECK(prime_extrusion(1.35f).find(" F600") != std::string::npos);
}

TEST_CASE("A load's feed and purge hold to the head's limit", "[purge_flow]") {
    mf::Request r = helix::test::load_request();
    r.filament_diameter_mm = kDiameter;
    const auto purge_stage = [&]() {
        for (const auto& s : mf::plan(r)) {
            if (s.step == mf::Step::Purge) {
                return s.gcode;
            }
        }
        return std::string{};
    };
    // Unknown limit: 5 mm/s as before.
    CHECK(purge_stage().find("G1 E50 F300\nG1 E50 F300\nG1 E-10") != std::string::npos);
    // 6 mm³/s: 149 mm/min for both extrusions, the retract untouched.
    r.heads[0].max_flow_mm3_s = 6.0f;
    CHECK(purge_stage().find("G1 E50 F149\nG1 E50 F149\nG1 E-10 F1800") != std::string::npos);
    // A limit above 12.02 mm³/s keeps 5 mm/s.
    r.heads[0].max_flow_mm3_s = 20.0f;
    CHECK(purge_stage().find("G1 E50 F300\nG1 E50 F300") != std::string::npos);
}

TEST_CASE("The AD5X runout purge holds to the lane's limit", "[purge_flow]") {
    const AmsBackendAd5xIfs::BinPurgeMacros none{};
    CHECK(AmsBackendAd5xIfs::runout_purge_gcode(none) == "M83\nG1 E50 F600");
    CHECK(AmsBackendAd5xIfs::runout_purge_gcode(none, 6.0f, kDiameter) == "M83\nG1 E50 F149");
    CHECK(AmsBackendAd5xIfs::runout_purge_gcode(none, 30.0f, kDiameter) == "M83\nG1 E50 F600");
}

namespace {

// The Bambu PLA Basic product states 21 mm³/s, PLA's type default 12.
constexpr const char* kBambuPla = "bambu-lab-bambu-pla-basic";

std::string load_purge_stage(int head, const std::string& material, const std::string& catalog_id) {
    helix::test::ToolChangerHelper tc(3);
    ToolChangerTestAccess::set_lane_filament(tc, head, material, catalog_id);
    const mf::Request r = ToolChangerTestAccess::build_feed_request(tc, {head}, true);
    for (const auto& s : mf::plan(r)) {
        if (s.step == mf::Step::Purge) {
            return s.gcode;
        }
    }
    return {};
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "A toolchanger load takes its limit from the lane's filament",
                 "[purge_flow]") {
    helix::test::ScopedMaterialFlow flow;
    // PLA's type limit of 12 mm³/s is just under the 5 mm/s feed's 12.02.
    CHECK(load_purge_stage(1, "PLA", "").find("G1 E50 F299\nG1 E50 F299") != std::string::npos);
    // The lane's own catalog product states 21: no change.
    CHECK(load_purge_stage(1, "PLA", kBambuPla).find("G1 E50 F300\nG1 E50 F300") !=
          std::string::npos);
    // The user's value for the material outranks both.
    flow.user_limit("PLA", 6.0f);
    CHECK(load_purge_stage(1, "PLA", kBambuPla).find("G1 E50 F149\nG1 E50 F149") !=
          std::string::npos);
    // The printer's own filament diameter sets the strand's cross-section.
    {
        helix::test::ScopedFilamentDiameter wide(2.85f);
        CHECK(load_purge_stage(1, "PLA", kBambuPla).find("G1 E50 F56\nG1 E50 F56") !=
              std::string::npos);
    }
    // A lane naming no material: today's speed.
    CHECK(load_purge_stage(2, "", "").find("G1 E50 F300\nG1 E50 F300") != std::string::npos);
}

namespace {

/// A backend with one lane loaded at the toolhead with the given filament.
struct LoadedLaneBackend : AmsBackendMock {
    LoadedLaneBackend() : AmsBackendMock(1) {}
    SlotInfo lane;
    [[nodiscard]] bool is_filament_loaded() const override {
        return true;
    }
    [[nodiscard]] int get_current_slot() const override {
        return 0;
    }
    [[nodiscard]] SlotInfo get_slot_info(int) const override {
        return lane;
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "The Filament purge takes its limit from the loaded filament",
                 "[purge_flow]") {
    helix::test::ScopedMaterialFlow flow;
    AmsState::instance().init_subjects(true);
    AmsState::instance().clear_backends();
    auto backend = std::make_unique<LoadedLaneBackend>();
    LoadedLaneBackend* loaded = backend.get();
    AmsState::instance().set_backend(std::move(backend));
    struct Teardown {
        ~Teardown() {
            AmsState::instance().clear_backends();
            AmsState::instance().deinit_subjects();
        }
    } teardown;

    loaded->lane.material = "PLA";
    CHECK(ui::filament_purge_fallback_gcode() == "M83\nG1 E50 F299");
    loaded->lane.catalog_id = kBambuPla;
    CHECK(ui::filament_purge_fallback_gcode() == "M83\nG1 E50 F523");
    flow.user_limit("PLA", 6.0f);
    CHECK(ui::filament_purge_fallback_gcode() == "M83\nG1 E50 F149");
    {
        helix::test::ScopedFilamentDiameter wide(2.85f);
        CHECK(ui::filament_purge_fallback_gcode() == "M83\nG1 E50 F56");
    }
    // A lane naming no material: today's speed.
    loaded->lane = SlotInfo{};
    CHECK(ui::filament_purge_fallback_gcode() == "M83\nG1 E50 F600");
}

TEST_CASE("A feed rate is held to the limit through the strand's cross-section",
          "[purge_flow][max_flow]") {
    // 6 mm³/s through 2.405 mm² is 2.49 mm/s: 149 mm/min.
    CHECK(max_flow::feed_speed_for_flow(6.0f, kDiameter) == Catch::Approx(2.495f).margin(0.001));
    CHECK(max_flow::hold_feed_rate_mm_min(600, 6.0f, kDiameter) == 149);
    // A limit above the request leaves it, and so does no limit.
    CHECK(max_flow::hold_feed_rate_mm_min(600, 30.0f, kDiameter) == 600);
    CHECK(max_flow::hold_feed_rate_mm_min(600, 0.0f, kDiameter) == 600);
    // No strand area: nothing to divide by.
    CHECK(max_flow::hold_feed_rate_mm_min(600, 6.0f, 0.0f) == 600);
}
