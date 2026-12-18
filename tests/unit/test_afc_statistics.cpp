// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/afc_test_access.h"
#include "../test_helpers/afc_test_fixtures.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "afc_statistics.h"
#include "ams_statistics_source.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::CounterState;
using helix::SwapPhase;
using helix::afc::StatisticsContext;

namespace {

// afc_stats as AFC writes it on a two-tool rig: the first extruder's toolchange
// counts under change_count, the second's under its cut entry.
nlohmann::json two_tool_stats() {
    return nlohmann::json::parse(R"({
        "extruder": {
            "cut": {"cut_total": 9500, "cut_total_since_changed": 9100, "last_blade_changed": "N/A"},
            "change_count": {"total": 300, "tool_load": 310, "tool_unload": 305,
                             "tool_selected": 3, "tool_unselected": 3}
        },
        "extruder1": {
            "cut": {"cut_total": 120, "cut_total_since_changed": 10000, "last_blade_changed": "N/A",
                    "total": 100, "tool_load": 90, "tool_unload": 95}
        },
        "error_stats": {"changes_without_error": 57, "last_load_error": "2026-11-02 10:00",
                        "total_load_errors": 4, "total_unload_errors": 1},
        "average_time": {"new_average_calc": 1, "tool_load": 8000.0, "tool_unload": 4000.0,
                         "tool_change": 20000.0},
        "lane1": {"load_count": 210},
        "lane3": {"load_count": 7},
        "AFC_espooler lane1": {"n20_runtime_fwd": 400}
    })",
                                 nullptr, false);
}

const helix::MaintenanceCounter* find(const helix::AmsStatistics& s, const std::string& id) {
    for (const auto& c : s.counters) {
        if (c.id == id) {
            return &c;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("AFC statistics read each extruder's blade and toolchanges", "[statistics][afc]") {
    StatisticsContext ctx;
    ctx.cut_threshold = 10000;
    ctx.lanes = {{"lane1", 0}, {"lane2", 1}, {"lane3", 2}};
    const auto s = helix::afc::read_statistics(two_tool_stats(), ctx);
    REQUIRE(s.available);

    CHECK(s.total_swaps == 400);
    CHECK(s.total_loads == 400);
    CHECK(s.total_unloads == 400);
    CHECK(s.load_errors == 4);
    CHECK(s.unload_errors == 1);
    CHECK(s.swaps_since_incident == 57);

    SECTION("summed times average over their own counts") {
        const auto& avg = s.average_swap_seconds;
        CHECK(*avg[static_cast<size_t>(SwapPhase::Load)] == Catch::Approx(20.0));
        CHECK(*avg[static_cast<size_t>(SwapPhase::Unload)] == Catch::Approx(10.0));
        CHECK(*avg[static_cast<size_t>(SwapPhase::Total)] == Catch::Approx(50.0));
    }
    SECTION("a blade is due at the threshold, and warned of 1000 cuts before") {
        const auto* first = find(s, "blade:extruder");
        const auto* second = find(s, "blade:extruder1");
        REQUIRE(first != nullptr);
        REQUIRE(second != nullptr);
        CHECK(first->scope == "extruder");
        CHECK(helix::classify_counter(*first) == CounterState::Approaching);
        CHECK(helix::classify_counter(*second) == CounterState::Over);
        CHECK(helix::counters_over_limit(s) == 1);
    }
    SECTION("lanes carry their load counts at their slot") {
        REQUIRE(s.lanes.size() == 2);
        CHECK(s.lanes[0].lane == 0);
        CHECK(s.lanes[0].loads == 210);
        CHECK(s.lanes[1].lane == 2);
    }
}

TEST_CASE("AFC statistics before AFC moved them read the old layout", "[statistics][afc]") {
    const auto old = nlohmann::json::parse(R"({
        "cut": {"cut_total": 50, "cut_total_since_changed": 50},
        "toolchange_count": {"total": 12, "tool_load": 13, "tool_unload": 12},
        "average_time": {"tool_load": 9.5, "tool_unload": 4.0, "tool_change": 30.0}
    })",
                                           nullptr, false);
    const auto s = helix::afc::read_statistics(old, StatisticsContext{});
    CHECK(s.total_swaps == 12);
    REQUIRE(s.counters.size() == 1);
    CHECK(s.counters[0].scope.empty());
    // A running average is shown as AFC kept it.
    CHECK(*s.average_swap_seconds[static_cast<size_t>(SwapPhase::Load)] == Catch::Approx(9.5));

    CHECK_FALSE(helix::afc::read_statistics(nlohmann::json(), StatisticsContext{}).available);
}

TEST_CASE("AFC blade resets name the extruder, and nothing else", "[statistics][afc]") {
    CHECK(helix::afc::counter_reset_gcode("blade:extruder1") ==
          "AFC_CHANGE_BLADE EXTRUDER=extruder1");
    CHECK(helix::afc::counter_reset_gcode("blade:extruder; FIRMWARE_RESTART").empty());
    CHECK(helix::afc::counter_reset_gcode("cutter_blade").empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC fetches its statistics once when a print ends",
                 "[statistics][afc]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    MoonrakerAPIMock api(client, state);
    helix::test::set_wire_state(state, helix::PrintJobState::STANDBY);
    client.mock_db_set("afc_stats", "error_stats", {{"changes_without_error", 7}});
    AmsBackendAfcTestHelper helper(&api, &client);
    AfcTestAccess::watch_print_lifecycle(helper);
    const auto* stats = helper.as<helix::IAmsStatistics>();
    REQUIRE(stats != nullptr);
    const auto settle = [this] {
        process_lvgl(10);
        helix::ui::UpdateQueue::instance().drain();
    };

    helix::test::set_wire_state(state, helix::PrintJobState::PRINTING);
    settle();
    CHECK_FALSE(stats->get_statistics().available);

    helix::test::set_wire_state(state, helix::PrintJobState::COMPLETE);
    settle();
    CHECK(stats->get_statistics().swaps_since_incident == 7);

    // Idle to idle is no print ending: no second fetch.
    client.mock_db_set("afc_stats", "error_stats", {{"changes_without_error", 8}});
    helix::test::set_wire_state(state, helix::PrintJobState::STANDBY);
    settle();
    CHECK(stats->get_statistics().swaps_since_incident == 7);

    helix::test::set_wire_state(state, helix::PrintJobState::PRINTING);
    settle();
    helix::test::set_wire_state(state, helix::PrintJobState::CANCELLED);
    settle();
    CHECK(stats->get_statistics().swaps_since_incident == 8);
    helix::test::set_wire_state(state, helix::PrintJobState::STANDBY);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "An AFC blade reset reads 0 until AFC's database writer catches up",
                 "[statistics][afc]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    MoonrakerAPIMock api(client, state);
    const auto blade = [](int64_t cuts) {
        return nlohmann::json{{"cut", {{"cut_total", 9000}, {"cut_total_since_changed", cuts}}}};
    };
    client.mock_db_set("afc_stats", "extruder", blade(4001));
    AmsBackendAfcTestHelper helper(&api, &client);
    auto* stats = helper.as<helix::IAmsStatistics>();
    REQUIRE(stats != nullptr);
    const auto settle = [this] {
        process_lvgl(10);
        helix::ui::UpdateQueue::instance().drain();
    };
    const auto cuts = [&] {
        const auto statistics = stats->get_statistics();
        const auto* c = find(statistics, "blade:extruder");
        return c ? c->count : -1;
    };
    stats->refresh_statistics();
    settle();
    REQUIRE(cuts() == 4001);

    // AFC answers the command before its writer thread stores the zero.
    REQUIRE(stats->reset_counter("blade:extruder").success());
    REQUIRE(helper.pending_macro_ack);
    helper.pending_macro_ack();
    settle();
    CHECK(cuts() == 0);

    stats->refresh_statistics();
    settle();
    CHECK(cuts() == 0);

    // The write lands, and the blade has cut twice since.
    client.mock_db_set("afc_stats", "extruder", blade(2));
    stats->refresh_statistics();
    settle();
    CHECK(cuts() == 2);

    // Held no longer: the next reading is the database's.
    client.mock_db_set("afc_stats", "extruder", blade(4500));
    stats->refresh_statistics();
    settle();
    CHECK(cuts() == 4500);
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC's blade limit is the tool_cut_threshold its config sets",
                 "[statistics][afc][cut_threshold]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    MoonrakerAPIMock api(client, state);
    client.mock_db_set("afc_stats", "extruder",
                       {{"cut", {{"cut_total", 9000}, {"cut_total_since_changed", 4001}}}});
    AmsBackendAfcTestHelper helper(&api, &client);
    auto* stats = helper.as<helix::IAmsStatistics>();
    REQUIRE(stats != nullptr);
    const auto limit = [&] {
        stats->refresh_statistics();
        process_lvgl(10);
        helix::ui::UpdateQueue::instance().drain();
        const auto statistics = stats->get_statistics();
        const auto* c = find(statistics, "blade:extruder");
        REQUIRE(c != nullptr);
        return c->limit;
    };
    const auto configfile = [](nlohmann::json afc_section) {
        return nlohmann::json{
            {"result", {{"status", {{"configfile", {{"settings", {{"AFC", afc_section}}}}}}}}}};
    };

    // AFC's own default until its config says otherwise.
    CHECK(limit() == helix::afc::kDefaultToolCutThreshold);

    AfcTestAccess::apply_configfile_topology(
        helper,
        AmsBackendAfc::parse_configfile_topology(configfile({{"tool_cut_threshold", 5000}})));
    CHECK(limit() == 5000);

    // A config that sets none puts the default back.
    AfcTestAccess::apply_configfile_topology(
        helper, AmsBackendAfc::parse_configfile_topology(configfile({{"tool_cut", true}})));
    CHECK(limit() == helix::afc::kDefaultToolCutThreshold);
}
