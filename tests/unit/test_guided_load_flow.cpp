// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The stock load wizards and the flow that walks them.

#include "filament_macro_profiles.h"
#include "guided_load_flow.h"

#include <map>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::GuidedLoadFlow;
using helix::GuidedLoadStage;
using helix::filament_macros::guided_load;

using helix::filament_macros::GuidedLoad;

namespace {

GuidedLoad steps() {
    auto g = guided_load("M604", {{"S", "230"}});
    REQUIRE(g.has_value());
    return *g;
}

} // namespace

TEST_CASE("guided_load: QIDI's M604 is a wizard, rendered for the temperature", "[guided_load]") {
    const GuidedLoad g = steps();
    CHECK(g.waiting_object == "print_stats_manager");
    CHECK(g.waiting_field == "sub_status");
    CHECK(g.waiting_value == "push_filamenting");
    CHECK(g.feed == "SET_PRINT_SUB_STATUS SUB_STATUS=bit_filamenting\nM604 T1 S230");
    CHECK(g.retry == "M604 T1 S230");
    CHECK(g.flush == "M604 T2 S230");
    CHECK(g.release == "SET_PRINT_MAIN_STATUS MAIN_STATUS=ready");
    CHECK(g.cleanup == "M104 S0\nENABLE_ALL_SENSOR");
}

TEST_CASE("guided_load: M604 takes its own temperature, in any case, or its default",
          "[guided_load]") {
    CHECK_FALSE(guided_load("LOAD_FILAMENT", {}).has_value());
    CHECK_FALSE(guided_load("M603", {}).has_value());
    CHECK_FALSE(guided_load("", {}).has_value());
    const struct {
        const char* name;
        std::map<std::string, std::string> sent;
        const char* retry;
    } rows[] = {
        {"nothing sent", {}, "M604 T1 S250"},
        {"its parameter, in any case", {{"s", "215"}}, "M604 T1 S215"},
        {"another macro's parameter",
         {{"EXTRUDER_TEMP", "215"}, {"NOZZLE_TEMP", "215"}},
         "M604 T1 S250"},
        {"unreadable", {{"S", "hot"}}, "M604 T1 S250"},
        {"zero", {{"S", "0"}}, "M604 T1 S250"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto g = guided_load("m604", {row.sent.begin(), row.sent.end()});
        REQUIRE(g.has_value());
        CHECK(g->retry == row.retry);
    }
}

TEST_CASE("GuidedLoadFlow: a waiting printer walks from the push to Finished", "[guided_load]") {
    GuidedLoadFlow flow(steps(), /*waits_for_push=*/true);
    REQUIRE(flow.stage() == GuidedLoadStage::AwaitPush);
    CHECK(flow.command_finished(true).empty()); // nothing in flight
    CHECK(flow.stage() == GuidedLoadStage::AwaitPush);

    CHECK(flow.filament_detected() == steps().feed);
    CHECK(flow.stage() == GuidedLoadStage::Feeding);
    // A second edge or a tap while the bite runs must not stack a second feed.
    CHECK(flow.filament_detected().empty());
    CHECK(flow.extrude().empty());
    CHECK(flow.done().empty());

    CHECK(flow.command_finished(true).empty());
    CHECK(flow.stage() == GuidedLoadStage::ConfirmOutput);
    CHECK(flow.filament_detected().empty());
    CHECK(flow.stage() == GuidedLoadStage::ConfirmOutput);
    CHECK(flow.extrude() == steps().retry);
    CHECK(flow.stage() == GuidedLoadStage::Feeding);
    CHECK(flow.command_finished(true).empty());

    CHECK(flow.done() == steps().flush + "\n" + steps().cleanup);
    CHECK(flow.stage() == GuidedLoadStage::Finishing);
    CHECK(flow.command_finished(true).empty());
    CHECK(flow.stage() == GuidedLoadStage::Finished);
    CHECK(flow.ended());
    CHECK(flow.cancel().empty());
    CHECK(flow.extrude().empty());
    CHECK(flow.command_finished(false).empty());

    // The same push step by tap, and a cancel while the flush is still running releases.
    GuidedLoadFlow tapped(steps(), true);
    CHECK(tapped.extrude() == steps().feed);
    (void)tapped.command_finished(true);
    (void)tapped.done();
    CHECK(tapped.cancel() == steps().release + "\n" + steps().cleanup);
}
