// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_nozzle_size.cpp
 * @brief The nozzle-size capability layer: which heads a printer has, how each
 *        head's size can change, and the one resolver every consumer reads.
 */

#include "../lvgl_test_fixture.h"
#include "core/update_queue.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "nozzle_size.h"
#include "print_lifecycle_state.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "snapmaker_nozzle_properties.h"

#include <cmath>
#include <limits>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::nozzle_size;

namespace {

PrinterInputs mainline(std::vector<std::optional<double>> config) {
    PrinterInputs in;
    in.config_diameters = std::move(config);
    in.size_command = CommandProbe::Absent;
    return in;
}

PrinterInputs k2_like() {
    PrinterInputs in = mainline({0.4});
    in.size_command = CommandProbe::Present;
    return in;
}

PrinterInputs u1_like() {
    PrinterInputs in;
    in.live_diameters = {0.4, 0.4, 0.4, 0.4};
    in.live_volume_types = {"standard", "standard", "standard", "standard"};
    in.vendor_records_present = true;
    in.vendor_choices = {0.2, 0.4, 0.6, 0.8};
    return in;
}

} // namespace

TEST_CASE("nozzle size: each tool resolves to the head it prints with", "[nozzle_size]") {
    // Lane tools on one extruder are one head.
    const PrinterInputs one = mainline({0.6});
    const std::vector<std::string> lanes = {"extruder", "extruder", "extruder", "extruder"};
    REQUIRE(nozzle_capability(one).heads.size() == 1);
    for (int tool = 0; tool < 4; ++tool) {
        CHECK(head_nozzle_for_tool(one, lanes, tool) == std::optional<double>(0.6));
    }
    CHECK_FALSE(head_nozzle_for_tool(one, lanes, 4).has_value());

    // Each tool of a changer has its own extruder.
    const PrinterInputs two = mainline({0.4, 0.6});
    CHECK(head_nozzle_for_tool(two, {"extruder", "extruder1"}, 1) == std::optional<double>(0.6));
    CHECK(head_nozzle_for_tool(two, {}, 1) == std::optional<double>(0.6));
    CHECK_FALSE(head_nozzle_for_tool(two, {"", "extruder1"}, 0).has_value());
}

TEST_CASE("nozzle size: vendor nozzle records make every head a vendor call with the "
          "firmware's list",
          "[nozzle_size]") {
    PrinterInputs in;
    in.live_diameters = {0.4, 0.4, 0.6, 0.4};
    in.vendor_records_present = true;
    in.vendor_choices = {0.2, 0.4, 0.6, 0.8};
    const Capability cap = nozzle_capability(in);
    REQUIRE(cap.heads.size() == 4);
    for (const auto& h : cap.heads) {
        CHECK(h.mechanism == Mechanism::VendorRpc);
        CHECK(h.settable);
        CHECK(h.idle_only);
        CHECK_FALSE(h.restart_required);
        CHECK(h.choices == std::vector<double>{0.2, 0.4, 0.6, 0.8});
    }
    CHECK(cap.heads[2].current == std::optional<double>(0.6));
    for (const auto& h : cap.heads) {
        CHECK(h.flow_variants == std::vector<std::string>{"Standard", "High Flow"});
    }
}

TEST_CASE("nozzle size plan: a vendor flow change names the head's own diameter", "[nozzle_size]") {
    const ChangePlan plan = plan_flow_change(u1_like(), 1, "High Flow");
    REQUIRE(plan.kind == ChangePlan::Kind::VendorRpc);
    CHECK(plan.params["extruder"] == 1);
    CHECK(plan.params["diameter"] == 0.4);
    CHECK(plan.params["volume_type"] == "high_flow");
    CHECK(plan_flow_change(u1_like(), 1, "Turbo").kind == ChangePlan::Kind::Refused);
}

TEST_CASE("nozzle size: a vendor head reports its flow variant and when it can change",
          "[nozzle_size]") {
    PrinterInputs in = u1_like();
    in.live_volume_types[2] = "high_flow";
    in.live_diameters[3] = 0.6;
    const Capability cap = nozzle_capability(in);
    CHECK(cap.heads[0].flow_current == "Standard");
    CHECK(cap.heads[0].flow_changeable);
    CHECK(cap.heads[2].flow_current == "High Flow");
    CHECK(cap.heads[2].flow_changeable);
    // 0.6 mm has no High Flow parameters: the head is on standard and cannot switch.
    CHECK_FALSE(cap.heads[3].flow_changeable);
    CHECK_FALSE(cap.heads[3].flow_note.empty());
}

TEST_CASE("nozzle size: only a config change asks about a restart, and a small vendor nozzle "
          "asks about filament",
          "[nozzle_size]") {
    CHECK(confirm_message(plan_change(mainline({0.4}), 0, 0.6), 0.6).has_value());
    CHECK(confirm_message(plan_change(k2_like(), 0, 0.6), 0.6).has_value());
    const auto small = confirm_message(plan_change(u1_like(), 0, 0.2), 0.2);
    REQUIRE(small.has_value());
    CHECK(small->find("0.2 mm") != std::string::npos);
    CHECK_FALSE(confirm_message(plan_change(u1_like(), 0, 0.6), 0.6).has_value());
    CHECK_FALSE(confirm_message(plan_change(mainline({0.4}), 0, 0.4), 0.4).has_value());
}

TEST_CASE("nozzle size plan: a flow type off a vendor head is stored and applies at once",
          "[nozzle_size]") {
    PrinterInputs printing = mainline({0.4});
    printing.printing = true;
    PrinterInputs supervised = mainline({0.4});
    supervised.config_supervised = true;
    for (const PrinterInputs& in : {mainline({0.4}), k2_like(), printing, supervised}) {
        const ChangePlan plan = plan_flow_change(in, 0, "High Flow");
        REQUIRE(plan.kind == ChangePlan::Kind::StoredFlow);
        CHECK(plan.extruder_index == 0);
        CHECK(plan.value == "high_flow");
        CHECK_FALSE(confirm_message(plan, 0.0).has_value());
    }
    PrinterInputs high = mainline({0.4});
    high.stored_volume_types = {"high_flow"};
    CHECK(plan_flow_change(high, 0, "High Flow").kind == ChangePlan::Kind::Refused);
    CHECK(plan_flow_change(high, 0, "Standard").kind == ChangePlan::Kind::StoredFlow);
    CHECK(plan_flow_change(mainline({0.4}), 0, "Turbo").kind == ChangePlan::Kind::Refused);
    CHECK(plan_flow_change(mainline({0.4}), 3, "High Flow").kind == ChangePlan::Kind::Refused);
}

TEST_CASE("nozzle size: discovery finds the command on the K2 persona only", "[nozzle_size]") {
    {
        MoonrakerClientMock plain;
        probe_size_command(plain);
        CHECK(size_command_state() == CommandProbe::Absent);
        helix::ui::UpdateQueue::instance().drain();
    }
    {
        MoonrakerClientMock k2(MoonrakerClientMock::PrinterType::CREALITY_K2_PLUS);
        probe_size_command(k2);
        CHECK(size_command_state() == CommandProbe::Present);
        helix::ui::UpdateQueue::instance().drain();
        k2.gcode_script("SET_NOZZLE_DIAMETER VALUE=0.6");
        CHECK(k2.impl().fitted_nozzle(0).diameter_mm == Catch::Approx(0.6));
    }
    set_size_command_state(CommandProbe::Unknown);
}

TEST_CASE("nozzle size: a lost probe answer is asked for again", "[nozzle_size]") {
    MoonrakerClientMock client;
    client.fail_next("printer.gcode.help", MoonrakerError::unknown("link dropped"));
    probe_size_command(client);
    CHECK(size_command_state() == CommandProbe::Unknown);

    int settled = 0;
    set_size_command_listener([&settled]() { ++settled; });
    reprobe_size_command_if_unknown(client);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(size_command_state() == CommandProbe::Absent);
    CHECK(settled == 1);

    // A known answer is not asked for again.
    client.fail_next("printer.gcode.help", MoonrakerError::unknown("again"));
    reprobe_size_command_if_unknown(client);
    CHECK(size_command_state() == CommandProbe::Absent);

    set_size_command_listener({});
    set_size_command_state(CommandProbe::Unknown);
}
