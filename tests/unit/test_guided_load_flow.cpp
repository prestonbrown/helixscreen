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
using helix::filament_macros::guided_load_waits;
using helix::filament_macros::GuidedLoad;
using helix::filament_macros::restore_after;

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

TEST_CASE("guided_load_waits: reads the reported field from a query reply", "[guided_load]") {
    const GuidedLoad g = steps();
    const auto reply = [](const char* sub) {
        return nlohmann::json{
            {"result", {{"status", {{"print_stats_manager", {{"sub_status", sub}}}}}}}};
    };
    CHECK(guided_load_waits(reply("push_filamenting"), g));
    CHECK_FALSE(guided_load_waits(reply(""), g));
    CHECK_FALSE(guided_load_waits(reply("bit_filamenting"), g));
    SECTION("firmware without the object answers no") {
        CHECK_FALSE(guided_load_waits(
            nlohmann::json{{"result", {{"status", nlohmann::json::object()}}}}, g));
        CHECK_FALSE(guided_load_waits(nlohmann::json(), g));
        CHECK_FALSE(guided_load_waits(nlohmann::json::array(), g));
    }
    SECTION("a non-string field answers no") {
        CHECK_FALSE(guided_load_waits(
            nlohmann::json{
                {"result", {{"status", {{"print_stats_manager", {{"sub_status", 3}}}}}}}},
            g));
    }
}

TEST_CASE("restore_after: the stock unload gets its sensor back, nothing else does",
          "[guided_load]") {
    CHECK(restore_after("M603") == "ENABLE_ALL_SENSOR");
    CHECK(restore_after("m603") == "ENABLE_ALL_SENSOR");
    CHECK(restore_after("M604").empty());
    CHECK(restore_after("UNLOAD_FILAMENT").empty());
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

TEST_CASE("GuidedLoadFlow: cancel, failure and Done send only what that firmware takes",
          "[guided_load][cold_pull]") {
    GuidedLoad bare;
    bare.feed = "M83\nG1 E60 F300";
    bare.retry = "M83\nG1 E20 F300";
    const std::string released = steps().release + "\n" + steps().cleanup;

    enum class End { Cancel, Fail, Done };
    const struct {
        const char* name;
        GuidedLoad load;
        bool waits;
        End end;
        std::string sent;
        GuidedLoadStage stage;
    } rows[] = {
        {"waiting, cancel", steps(), true, End::Cancel, released, GuidedLoadStage::Cancelled},
        {"waiting, failed step", steps(), true, End::Fail, released, GuidedLoadStage::Cancelled},
        {"older, Done", steps(), false, End::Done, steps().cleanup, GuidedLoadStage::Finishing},
        {"older, cancel", steps(), false, End::Cancel, steps().cleanup, GuidedLoadStage::Cancelled},
        {"older, failed step", steps(), false, End::Fail, steps().cleanup,
         GuidedLoadStage::Cancelled},
        {"no cleanup, Done", bare, true, End::Done, "", GuidedLoadStage::Finished},
        {"no cleanup, cancel", bare, true, End::Cancel, "", GuidedLoadStage::Cancelled},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        GuidedLoadFlow flow(row.load, row.waits);
        if (!row.waits) {
            // Its load macro already extruded, so it opens on the question.
            CHECK(flow.stage() == GuidedLoadStage::ConfirmOutput);
            CHECK(flow.filament_detected().empty());
        }
        std::string sent;
        if (row.end == End::Cancel) {
            sent = flow.cancel();
        } else if (row.end == End::Fail) {
            CHECK(flow.extrude() == (row.waits ? row.load.feed : row.load.retry));
            sent = flow.command_finished(false);
        } else {
            if (row.waits) {
                (void)flow.extrude();
                (void)flow.command_finished(true);
            }
            sent = flow.done();
        }
        CHECK(sent == row.sent);
        CHECK(flow.stage() == row.stage);
        if (flow.ended()) {
            CHECK(flow.cancel().empty());
            CHECK(flow.command_finished(false).empty());
        }
    }
}

// A manual load: the screen heats first (prestonbrown/helixscreen#2000)

TEST_CASE("GuidedLoadFlow: a manual load sends nothing until the nozzle is hot",
          "[guided_load][manual_load]") {
    GuidedLoadFlow flow = GuidedLoadFlow::after_preheat(helix::hand_feed_steps());
    CHECK(flow.stage() == GuidedLoadStage::Heating);
    CHECK(flow.extrude().empty());
    CHECK(flow.filament_detected().empty());
    CHECK(flow.done().empty());
    CHECK(flow.command_finished(true).empty());
    CHECK(flow.stage() == GuidedLoadStage::Heating);

    SECTION("heated, then the hand push, the feed, more, and Done") {
        flow.heated();
        CHECK(flow.stage() == GuidedLoadStage::AwaitPush);
        CHECK(flow.extrude() == "M83\nG1 E60 F300");
        CHECK(flow.command_finished(true).empty());
        CHECK(flow.stage() == GuidedLoadStage::ConfirmOutput);
        CHECK(flow.extrude() == "M83\nG1 E20 F300");
        CHECK(flow.command_finished(true).empty());
        // Nothing to flush or clean up: Done ends it at once.
        CHECK(flow.done().empty());
        CHECK(flow.stage() == GuidedLoadStage::Finished);
    }
    SECTION("a cancel while heating ends it with nothing to send") {
        CHECK(flow.cancel().empty());
        CHECK(flow.stage() == GuidedLoadStage::Cancelled);
        flow.heated();
        CHECK(flow.stage() == GuidedLoadStage::Cancelled);
    }
}

TEST_CASE("push_arrival_sensor: the Toolhead sensor when it reads, else Runout",
          "[guided_load][sensor]") {
    using helix::push_arrival_sensor;
    using helix::PushArrivalSensor;
    // A Toolhead sensor reading empty or loaded sees the filament at the gears,
    // whatever sits upstream in the Runout role (#2319).
    CHECK(push_arrival_sensor(0) == PushArrivalSensor::Toolhead);
    CHECK(push_arrival_sensor(1) == PushArrivalSensor::Toolhead);
    // None configured or unavailable (-1), or switched off (2): Runout stands in.
    CHECK(push_arrival_sensor(-1) == PushArrivalSensor::Runout);
    CHECK(push_arrival_sensor(2) == PushArrivalSensor::Runout);
}
