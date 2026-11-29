// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Each dryer backend's public start_drying(), driven across the request classes
// include/dryer_request.h judges: what it sends, or that it refuses and sends
// nothing. One case per backend; the AFC case lives with its fixture in
// test_afc_ace_unit.cpp.

#include "../helix_test_fixture.h"
#include "../test_helpers/ace_backend_test_helper.h"
#include "../test_helpers/ams_backend_openams_fixtures.h"
#include "../test_helpers/ams_backend_qidi_fixtures.h"
#include "../test_helpers/happy_hare_test_access.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "ams_backend_multiace.h"
#include "core/update_queue.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/registered_backend.h"

#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::test::OpenAmsHarness;
using helix::test::RecordingQidiBackend;

namespace {

constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
constexpr float kInf = std::numeric_limits<float>::infinity();

/// One request and what the backend sends for it; an empty @p sent means refused
/// with nothing sent.
struct Request {
    float temp_c;
    int duration_min;
    std::string sent;
};

/// The request classes every refusing ACE Pro backend judges alike: the inclusive
/// ends, a fraction (truncated in the command), and each refusal class.
std::vector<Request> ace_pro_requests(const std::string& prefix) {
    return {
        {35.0f, 1, prefix + "TEMP=35 DURATION=1"},
        {55.0f, 720, prefix + "TEMP=55 DURATION=720"},
        {45.9f, 240, prefix + "TEMP=45 DURATION=240"},
        {34.9f, 60, ""},
        {55.1f, 60, ""},
        {kNaN, 60, ""},
        {kInf, 60, ""},
        {-kInf, 60, ""},
        {45.0f, 0, ""},
        {45.0f, -1, ""},
        {45.0f, 721, ""},
    };
}

/// Drives every row through start_drying() and checks them once: each row whose
/// outcome differs is listed.
template <typename Backend, typename Sent>
void check_requests(Backend& backend, Sent& sent, int unit, const std::vector<Request>& rows) {
    std::vector<std::string> mismatches;
    for (const Request& row : rows) {
        sent.clear();
        const AmsError err = backend.start_drying(row.temp_c, row.duration_min, -1, unit);
        const bool as_expected =
            row.sent.empty() ? (!err.success() && sent.empty())
                             : (err.success() && sent == std::vector<std::string>{row.sent});
        if (!as_expected) {
            std::string got = err.success() ? "accepted:" : "refused:";
            for (const auto& g : sent) {
                got += " [" + std::string(g) + "]";
            }
            mismatches.push_back(std::to_string(row.temp_c) + "C " +
                                 std::to_string(row.duration_min) + "min: expected [" + row.sent +
                                 "], got " + got);
        }
    }
    std::string list;
    for (const auto& m : mismatches) {
        list += m + "\n";
    }
    INFO(list);
    CHECK(mismatches.empty());
}

class CapturingMultiAce : public test::StartedBackend<AmsBackendMultiAce> {
  public:
    std::vector<std::string> sent;
    AmsError execute_gcode(const std::string& gcode) override {
        sent.push_back(gcode);
        return AmsErrorHelper::success();
    }
};

nlohmann::json multiace_frame(const std::string& name) {
    std::string src = __FILE__;
    const auto pos = src.rfind("/tests/unit/");
    const std::string root = pos != std::string::npos ? src.substr(0, pos) + "/" : "";
    std::ifstream f(root + "tests/fixtures/multiace/" + name);
    REQUIRE(f.is_open());
    nlohmann::json j;
    f >> j;
    return nlohmann::json{{"ace", j}};
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "ACE start_drying refuses outside the ACE Pro's range",
                 "[dryer_request][ace]") {
    AmsBackendAceTestHelper backend;
    backend.set_running(true);
    check_requests(backend, backend.captured_gcodes, 0, ace_pro_requests("ACE_START_DRYING "));

    const AmsError cold = backend.start_drying(34.9f, 60);
    CHECK(cold.user_msg == "Invalid temperature");
    CHECK(cold.suggestion == "Set temperature between 35°C and 55°C");
    const AmsError long_cycle = backend.start_drying(45.0f, 721);
    CHECK(long_cycle.user_msg == "Invalid duration");
    CHECK(long_cycle.suggestion == "Set duration between 1 and 720 minutes");
}

TEST_CASE_METHOD(HelixTestFixture, "MultiACE start_drying refuses outside the ACE Pro's range",
                 "[dryer_request][multiace]") {
    CapturingMultiAce backend;
    backend.fire_status(multiace_frame("head_mode_4ace.json"));
    // Unit 2 is the first ACE.
    check_requests(backend, backend.sent, 2, ace_pro_requests("ACE_DRY ACE=1 "));
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

TEST_CASE("QIDI Box start_drying refuses outside the box's range", "[dryer_request][qidi_box]") {
    helix::test::StartedBackend<RecordingQidiBackend> backend;
    QidiBoxTestAccess::set_drying_timer_supported(backend, true);
    // The box's range is 35..90 C and 720 minutes; END_TIME is whole hours, at least one.
    check_requests(backend, backend.sent, 0,
                   {
                       {35.0f, 1, "ENABLE_BOX_DRY BOX=1 TEMP=35 END_TIME=1"},
                       {90.0f, 720, "ENABLE_BOX_DRY BOX=1 TEMP=90 END_TIME=12"},
                       {55.9f, 150, "ENABLE_BOX_DRY BOX=1 TEMP=55 END_TIME=2"},
                       {34.9f, 60, ""},
                       {90.1f, 60, ""},
                       {kNaN, 60, ""},
                       {kInf, 60, ""},
                       {-kInf, 60, ""},
                       {55.0f, 0, ""},
                       {55.0f, -1, ""},
                       {55.0f, 721, ""},
                   });
}

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS start_drying refuses outside the unit's range",
                 "[dryer_request][openams]") {
    OpenAmsHarness backend;
    backend.feed(openams_json::dryer_manager());
    // Unit 0 (ams_ht) states 45..80 C; the firmware takes up to seven days.
    check_requests(backend, backend.commands, 0,
                   {
                       {45.0f, 1, "OAMS_DRYER_START OAMS=1 TARGET=45 DURATION=60"},
                       {80.0f, 10080, "OAMS_DRYER_START OAMS=1 TARGET=80 DURATION=604800"},
                       {55.5f, 120, "OAMS_DRYER_START OAMS=1 TARGET=55.5 DURATION=7200"},
                       {85.0f, 60, ""},
                       {30.0f, 60, ""},
                       {kNaN, 60, ""},
                       {kInf, 60, ""},
                       {-kInf, 60, ""},
                       {55.0f, 0, ""},
                       {55.0f, -5, ""},
                       {55.0f, 999999, ""},
                   });
    const AmsError hot = backend.start_drying(85.0f, 60, -1, 0);
    CHECK(hot.user_msg == "Invalid temperature");
    CHECK(hot.suggestion == "Set temperature between 45°C and 80°C");
}

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS with no stated ceiling is held to the default one",
                 "[dryer_request][openams]") {
    // An unknown ceiling is never an unbounded heater: DryerInfo's default 70 C stands in.
    nlohmann::json ht = openams_json::dryer_device(true);
    ht["capabilities"]["dryer_target_max_c"] = 0.0;
    OpenAmsHarness backend;
    backend.feed(openams_json::dryer_manager(-1, ht));
    check_requests(backend, backend.commands, 0,
                   {
                       {70.0f, 60, "OAMS_DRYER_START OAMS=1 TARGET=70 DURATION=3600"},
                       {45.0f, 60, "OAMS_DRYER_START OAMS=1 TARGET=45 DURATION=3600"},
                       {71.0f, 60, ""},
                       {120.0f, 60, ""},
                       {44.0f, 60, ""},
                       {kInf, 60, ""},
                       {kNaN, 60, ""},
                   });
    CHECK(backend.start_drying(120.0f, 60, -1, 0).suggestion ==
          "Set temperature between 45°C and 70°C");
}

TEST_CASE("Happy Hare refuses a dryer request outside the heater's range",
          "[dryer_request][happy_hare]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> reg;
    AmsBackendHappyHareTestHelper& helper = *reg;
    helper.test_set_clock([] { return std::time_t{1000}; });
    helper.test_parse_mmu_state({{"drying_state", {{"active", false}}}});
    helper.initialize_test_gates(4);
    // No heater_max_temp stated: DryerInfo's 35..70 C and 720 minutes.
    check_requests(helper, helper.captured_gcodes, 0,
                   {
                       {35.0f, 1, "MMU_HEATER DRY=1 TEMP=35 TIMER=1"},
                       {70.0f, 720, "MMU_HEATER DRY=1 TEMP=70 TIMER=720"},
                       {34.9f, 60, ""},
                       {70.1f, 60, ""},
                       {kNaN, 60, ""},
                       {kInf, 60, ""},
                       {-kInf, 60, ""},
                       {50.0f, 0, ""},
                       {50.0f, -1, ""},
                       {50.0f, 721, ""},
                   });
    const AmsError hot = helper.start_drying(80.0f, 60);
    CHECK(hot.suggestion == "Set temperature between 35°C and 70°C");

    SECTION("a retarget outside the range sends no setpoint") {
        helper.clear_captured_gcodes();
        CHECK_FALSE(helper.update_drying(80.0f, -1, -1, 0).success());
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("a retime that cannot restart leaves the running cycle alone") {
        HappyHareTestAccess::dryer_info(helper).target_temp_c = 50.0f;
        helper.clear_captured_gcodes();
        CHECK_FALSE(helper.update_drying(-1.0f, 721, -1, 0).success());
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("a retime with no published target keeps a running cycle's target") {
        // Started at reactor 1000 s for 60 min; this frame is a minute in.
        helper.feed_mmu_status_at({{"drying",
                                    {{{"temp", 50},
                                      {"time", 60},
                                      {"start_time", 1000.0},
                                      {"end_time", 1000.0 + 60 * 60}}}}},
                                  1060.0);
        REQUIRE(HappyHareTestAccess::dryer_info(helper).target_temp_c == 0.0f);
        helper.clear_captured_gcodes();
        CHECK(helper.update_drying(-1.0f, 90, -1, 0).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER STOP=1", "MMU_HEATER DRY=1 TEMP=50 TIMER=90"});
    }
    SECTION("a retime after the cycle ended restarts nothing") {
        // The entry stays after its end: ended at reactor 1060 s, this frame is at 1200 s.
        helper.feed_mmu_status_at(
            {{"drying",
              {{{"temp", 50}, {"time", 1}, {"start_time", 1000.0}, {"end_time", 1060.0}}}}},
            1200.0);
        REQUIRE(HappyHareTestAccess::dryer_info(helper).target_temp_c == 0.0f);
        helper.clear_captured_gcodes();
        const AmsError err = helper.update_drying(-1.0f, 90, -1, 0);
        CHECK(err.user_msg == "Dryer is not running");
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("a retime with no target at all says the dryer is not running") {
        REQUIRE(HappyHareTestAccess::dryer_info(helper).target_temp_c == 0.0f);
        helper.clear_captured_gcodes();
        const AmsError err = helper.update_drying(-1.0f, 90, -1, 0);
        CHECK(err.user_msg == "Dryer is not running");
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("a heater_max_temp of 0 is held to the default ceiling") {
        HappyHareTestAccess::dryer_info(helper).max_temp_c = 0.0f;
        check_requests(helper, helper.captured_gcodes, 0,
                       {
                           {70.0f, 60, "MMU_HEATER DRY=1 TEMP=70 TIMER=60"},
                           {71.0f, 60, ""},
                           {34.0f, 60, ""},
                       });
    }
    SECTION("a ceiling below the default floor leaves every target up to it open") {
        HappyHareTestAccess::dryer_info(helper).max_temp_c = 30.0f;
        check_requests(helper, helper.captured_gcodes, 0,
                       {
                           {30.0f, 60, "MMU_HEATER DRY=1 TEMP=30 TIMER=60"},
                           {25.0f, 60, "MMU_HEATER DRY=1 TEMP=25 TIMER=60"},
                           {31.0f, 60, ""},
                       });
    }
}
