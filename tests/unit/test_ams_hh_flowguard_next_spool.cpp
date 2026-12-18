// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Happy Hare FlowGuard and buffer-spring controls, assigning the next loaded
// spool (Happy Hare and AFC), and the TD-1 scan on a gate.

#include "../test_helpers/afc_test_fixtures.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "ams_backend_afc.h"
#include "ams_backend_happy_hare.h"
#include "ams_next_spool.h"
#include "ams_state.h"
#include "ams_types.h"
#include "error_event.h"
#include "happy_hare_status_parse.h"
#include "test_helpers/device_action_controls.h"
#include "test_helpers/happy_hare_fixture.h"
#include "test_helpers/happy_hare_test_access.h"

#include <any>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsBackendAfcTestHelper;
using helix::AmsBackendHappyHareTestHelper;
using helix::INextSpoolAssign;
using helix::test::connect_with_fixture;
using helix::test::feed_params;
using helix::test::HhFourGatesWithClient;
using helix::test::v4_control_rows;

namespace {

/// A status notification stamped with Klipper's reactor clock @p eventtime.
void feed_at(AmsBackendHappyHareTestHelper& helper, const nlohmann::json& params,
             double eventtime) {
    nlohmann::json notification;
    notification["params"] = nlohmann::json::array({params, eventtime});
    HappyHareTestAccess::handle_status_update(helper, notification);
}

/// The single-unit v4 fixture with a buffer named on its unit.
nlohmann::json fixture_with_buffer(const nlohmann::json& buffer_section) {
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
    fx["configfile_settings"]["mmu_unit unit0"]["buffer"] = "Buffer0";
    fx["configfile_settings"]["mmu_buffer buffer0"] = buffer_section;
    return fx;
}

const nlohmann::json kBufferFlowguard = {{"enabled", true},  {"active", false}, {"trigger", ""},
                                         {"reason", ""},     {"level", 0.0},    {"max_clog", 0.0},
                                         {"max_tangle", 0.0}};

} // namespace

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare FlowGuard switches through MMU_FLOWGUARD where Happy Hare accepts it",
                 "[ams][happy_hare][hh_v4][hh_v4_controls][flowguard]") {
    helper.set_running(true);

    SECTION("single unit: the row follows flowguard.enabled and sends no UNIT") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
        connect_with_fixture(helper, client, fx);
        feed_params(helper, {{"mmu", fx["mmu_status"]}});
        CHECK(v4_control_rows(helper).count("flowguard") == 0);

        feed_params(helper,
                    {{"mmu", {{"sync_feedback_enabled", true}, {"flowguard", kBufferFlowguard}}}});
        auto rows = v4_control_rows(helper);
        REQUIRE(rows.count("flowguard") == 1);
        CHECK(rows["flowguard"].enabled);
        CHECK(*std::any_cast<bool>(&rows["flowguard"].current_value));

        helper.clear_captured_gcodes();
        CHECK(helper.execute_device_action("flowguard", std::any(false)).success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"MMU_FLOWGUARD ENABLE=0"});

        // Buffer FlowGuard with sync feedback off: Happy Hare refuses the command.
        feed_params(helper, {{"mmu", {{"sync_feedback_enabled", false}}}});
        CHECK_FALSE(v4_control_rows(helper)["flowguard"].enabled);

        // An encoder carries FlowGuard on its own, buffer or no buffer.
        feed_params(
            helper,
            {{"mmu",
              {{"sync_feedback_enabled", nullptr},
               {"flowguard", {{"enabled", false}, {"active", false}, {"encoder_mode", 2}}}}}});
        rows = v4_control_rows(helper);
        CHECK(rows["flowguard"].enabled);
        CHECK_FALSE(*std::any_cast<bool>(&rows["flowguard"].current_value));

        // Null: the selected unit has neither, so the row goes.
        feed_params(helper, {{"mmu", {{"flowguard", nullptr}}}});
        CHECK(v4_control_rows(helper).count("flowguard") == 0);
    }
    SECTION("two units: the command names the selected unit") {
        auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
        connect_with_fixture(helper, client, fx);
        fx["mmu_status"]["sync_feedback_enabled"] = true;
        fx["mmu_status"]["flowguard"] = kBufferFlowguard;
        feed_params(helper, {{"mmu", fx["mmu_status"]}});
        helper.clear_captured_gcodes();
        CHECK(helper.execute_device_action("flowguard", std::any(true)).success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"MMU_FLOWGUARD ENABLE=1 UNIT=1"});
    }
}

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare offers Release Buffer Spring only for a proportional sprung buffer",
                 "[ams][happy_hare][hh_v4][hh_v4_controls][buffer_release]") {
    helper.set_running(true);
    const nlohmann::json sync = {{"sync_feedback_enabled", true}};

    SECTION("an analog buffer with a spring rest: offered once filament is loaded") {
        const auto fx =
            fixture_with_buffer({{"analog_pin", "PA3"}, {"buffer_spring_state", "tension"}});
        connect_with_fixture(helper, client, fx);
        feed_params(helper, {{"mmu", {{"filament", "Unloaded"}, {"filament_pos", 0}}}});
        feed_params(helper, {{"mmu", sync}});
        auto rows = v4_control_rows(helper);
        REQUIRE(rows.count("sync_feedback_release") == 1);
        CHECK_FALSE(rows["sync_feedback_release"].enabled);
        CHECK(rows["sync_feedback_release"].moves_machine);

        feed_params(helper, {{"mmu", {{"filament", "Loaded"}, {"filament_pos", 10}}}});
        CHECK(v4_control_rows(helper)["sync_feedback_release"].enabled);
        helper.clear_captured_gcodes();
        CHECK(helper.execute_device_action("sync_feedback_release", {}).success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"MMU_SYNC_FEEDBACK RELEASE=1"});
    }
    SECTION("no analog sensor, or no spring rest: not offered") {
        const auto buffer =
            GENERATE(nlohmann::json{{"tension_pin", "PA4"}, {"buffer_spring_state", "tension"}},
                     nlohmann::json{{"analog_pin", "PA3"}, {"buffer_spring_state", "none"}},
                     nlohmann::json{{"analog_pin", "PA3"}});
        INFO(buffer.dump());
        connect_with_fixture(helper, client, fixture_with_buffer(buffer));
        feed_params(helper, {{"mmu", sync}});
        CHECK(v4_control_rows(helper).count("sync_feedback_release") == 0);
    }
}

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare assigns the next loaded spool with NEXT_SPOOLID, never in pull mode",
                 "[ams][happy_hare][next_spool]") {
    helper.set_running(true);
    auto* next = helper.as<INextSpoolAssign>();
    REQUIRE(next != nullptr);
    CHECK(next->reports_pending_next_spool());

    feed_params(helper, {{"mmu", {{"spoolman_support", "push"}}}});
    CHECK(next->next_spool_refusal() == nullptr);
    helper.clear_captured_gcodes();
    CHECK(next->assign_next_spool(12).success());
    CHECK(next->assign_next_spool(0).success());
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_GATE_MAP NEXT_SPOOLID=12", "MMU_GATE_MAP NEXT_SPOOLID=0"});

    feed_params(helper, {{"mmu", {{"spoolman_support", "pull"}}}});
    CHECK(next->next_spool_refusal() != nullptr);
    helper.clear_captured_gcodes();
    CHECK_FALSE(next->assign_next_spool(12).success());
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare's pending spool lapses at its reactor-time timeout in wall time",
                 "[ams][happy_hare][next_spool]") {
    HappyHareTestAccess::now_fn(helper) = [] { return std::time_t{1'700'000'000}; };

    feed_at(helper, {{"mmu", {{"pending_spool_id", 12}, {"pending_spool_id_timeout", 1300.0}}}},
            1000.0);
    auto info = helper.get_system_info();
    CHECK(info.pending_spool_id == 12);
    CHECK(info.pending_spool_expires_at == 1'700'000'300);

    // 4.2 publishes no timeout: pending with no end.
    feed_at(helper, {{"mmu", {{"pending_spool_id_timeout", nullptr}}}}, 1010.0);
    CHECK(helper.get_system_info().pending_spool_expires_at == 0);

    feed_at(helper, {{"mmu", {{"pending_spool_id", -1}, {"pending_spool_id_timeout", 1300.0}}}},
            1020.0);
    CHECK(helper.get_system_info().pending_spool_expires_at == 0);
}

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "A pending spool's timeout that arrives before Klipper's clock still lapses",
                 "[ams][happy_hare][next_spool]") {
    HappyHareTestAccess::now_fn(helper) = [] { return std::time_t{1'700'000'000}; };

    // Moonraker sends the timeout once; the frame carrying it has no eventtime.
    feed_params(helper,
                {{"mmu", {{"pending_spool_id", 12}, {"pending_spool_id_timeout", 1300.0}}}});
    feed_at(helper, {{"mmu", {{"spoolman_support", "push"}}}}, 1000.0);

    CHECK(helper.get_system_info().pending_spool_expires_at == 1'700'000'300);
}

TEST_CASE_METHOD(HhFourGatesWithClient, "Happy Hare's TD-1 scan lands on its gate as a measurement",
                 "[ams][happy_hare][td1]") {
    feed_params(helper, {{"mmu",
                          {{"gate_td", {nullptr, 1.8, nullptr, nullptr}},
                           {"gate_td1_color", {"", "3fc9b8", "", ""}}}}});
    CHECK_FALSE(helper.get_slot_info(0).has_scan());
    const auto scanned = helper.get_slot_info(1);
    REQUIRE(scanned.has_scan());
    CHECK(*scanned.scanned_color_rgb == 0x3FC9B8u);
    CHECK(scanned.scanned_td == Catch::Approx(1.8f));

    // Happy Hare clears both when the gate's filament changes.
    feed_params(helper, {{"mmu",
                          {{"gate_td", {nullptr, nullptr, nullptr, nullptr}},
                           {"gate_td1_color", {"", "", "", ""}}}}});
    CHECK_FALSE(helper.get_slot_info(1).has_scan());
    CHECK(helper.get_slot_info(1).scanned_td < 0.0f);
}

TEST_CASE("AFC assigns the next loaded spool with SET_NEXT_SPOOL_ID once it has Spoolman",
          "[ams][afc][next_spool]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    auto* next = helper.as<INextSpoolAssign>();
    REQUIRE(next != nullptr);
    CHECK_FALSE(next->reports_pending_next_spool());

    // AFC applies a next spool id only with Spoolman configured.
    CHECK(next->next_spool_refusal() != nullptr);
    CHECK_FALSE(next->assign_next_spool(5).success());
    CHECK(helper.captured_gcodes.empty());

    helper.feed_afc_state({{"spoolman", "http://spoolman.invalid:7912"}});
    CHECK(next->next_spool_refusal() == nullptr);
    CHECK(next->assign_next_spool(5).success());
    CHECK(next->assign_next_spool(0).success());
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"SET_NEXT_SPOOL_ID SPOOL_ID=5", "SET_NEXT_SPOOL_ID"});
}

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare FlowGuard trip: its reason on a line of its own, and Clog Settings",
                 "[ams][happy_hare][flowguard][error-center]") {
    helix::ClassifyContext ctx;
    ctx.is_paused = true;

    SECTION("a FlowGuard clog") {
        auto ev = helper.classify_error(
            "!! MMU issue detected. Print paused\nReason: A clog has been detected on extruder "
            "by FlowGuard and requires manual intervention\nFlowGuard trip reason: Compression "
            "stuck after 12.00 mm motion and 3.00 mm relief",
            ctx);
        REQUIRE(ev.has_value());
        const auto newline = ev->detail.find('\n');
        REQUIRE(newline != std::string::npos);
        CHECK(ev->detail.substr(0, newline).find("Compression stuck") == std::string::npos);
        CHECK(ev->detail.substr(newline + 1).find("Compression stuck after 12.00 mm") !=
              std::string::npos);

        int settings = 0;
        for (const auto& a : ev->recovery_actions) {
            if (a.guided_flow == helix::kClogSettingsFlowId) {
                ++settings;
                CHECK(a.gcode.empty());
            }
        }
        CHECK(settings == 1);
    }

    SECTION("a fault FlowGuard did not raise") {
        auto ev = helper.classify_error(
            "!! MMU issue detected. Print paused\nReason: Runout detected on gate 1 by encoder",
            ctx);
        REQUIRE(ev.has_value());
        CHECK(ev->detail.find('\n') == std::string::npos);
        for (const auto& a : ev->recovery_actions) {
            CHECK(a.guided_flow != helix::kClogSettingsFlowId);
        }
    }
}

TEST_CASE("Happy Hare sync feedback states name the buffer in the shared words",
          "[ams][happy_hare][buffer]") {
    using helix::BufferFeedback;
    using helix::happy_hare::sync_feedback_control;
    CHECK(sync_feedback_control("compressed") == BufferFeedback::Compressed);
    CHECK(sync_feedback_control("tension") == BufferFeedback::Expanded);
    CHECK(sync_feedback_control("neutral") == BufferFeedback::Neutral);
    CHECK(sync_feedback_control("inactive") == BufferFeedback::Inactive);
    CHECK(sync_feedback_control("disabled") == BufferFeedback::Off);
    CHECK(sync_feedback_control("unavailable") == BufferFeedback::None);
    CHECK(sync_feedback_control("") == BufferFeedback::None);
}

TEST_CASE("The next-load line counts down to the firmware's expiry", "[ams][next_spool]") {
    using helix::AmsState;
    CHECK(AmsState::next_load_text(0, "", 0, 1000).empty());
    CHECK(AmsState::next_load_text(-1, "", 2000, 1000).empty());

    const std::string forever = AmsState::next_load_text(12, "", 0, 1000);
    CHECK(forever.find("#12") != std::string::npos);
    CHECK(forever.find(':', forever.find("#12")) == std::string::npos);
    CHECK(AmsState::next_load_text(12, "PLA", 0, 1000).find("#12 PLA") != std::string::npos);

    CHECK(AmsState::next_load_text(12, "", 1000 + 272, 1000).find("(4:32)") != std::string::npos);
    CHECK(AmsState::next_load_text(12, "", 1000 + 5, 1000).find("(0:05)") != std::string::npos);
    // Past the expiry, before the firmware's next status drops it.
    CHECK(AmsState::next_load_text(12, "", 900, 1000).find("(0:00)") != std::string::npos);
}
