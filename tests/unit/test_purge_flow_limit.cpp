// SPDX-License-Identifier: GPL-3.0-or-later

// Every purge or prime extrusion HelixScreen writes itself stays within the
// material's max volumetric flow: the prime line, the Filament panel's purge,
// a mount-to-feed load, and the AD5X runout purge.

#include "../test_helpers/toolchanger_mount_feed_fixtures.h"
#include "ams_backend_ad5x_ifs.h"
#include "filament_op_router.h"
#include "max_flow.h"
#include "mount_feed_sequence.h"
#include "tuning_test_print.h"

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
    for (const auto& l : tuning::prime_line_lines(kBed, 0.2f, 0.45, kDiameter, max_flow_mm3_s)) {
        if (l.find(" E") != std::string::npos && l.find("E-") == std::string::npos &&
            l.find(" X") != std::string::npos) {
            return l;
        }
    }
    return {};
}

} // namespace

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
