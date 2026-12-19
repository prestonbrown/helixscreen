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

PrinterInputs k2_like_inputs() {
    PrinterInputs in = mainline({0.4});
    in.size_command = CommandProbe::Present;
    return in;
}

} // namespace

TEST_CASE("nozzle size: a single-extruder mainline printer edits its config", "[nozzle_size]") {
    const Capability cap = nozzle_capability(mainline({0.4}));
    REQUIRE(cap.heads.size() == 1);
    const HeadCapability& h = cap.heads[0];
    CHECK(h.extruder_index == 0);
    CHECK(h.extruder == "extruder");
    CHECK(h.current == std::optional<double>(0.4));
    CHECK(h.settable);
    CHECK(h.mechanism == Mechanism::ConfigEdit);
    CHECK(h.restart_required);
    CHECK(h.idle_only);
    CHECK(h.choices == std::vector<double>(kCommonSizes.begin(), kCommonSizes.end()));
}

TEST_CASE("nozzle size: a two-extruder config gives each head its own entry", "[nozzle_size]") {
    const Capability cap = nozzle_capability(mainline({0.4, 0.6}));
    REQUIRE(cap.heads.size() == 2);
    CHECK(cap.heads[1].extruder_index == 1);
    CHECK(cap.heads[1].extruder == "extruder1");
    CHECK(cap.heads[1].current == std::optional<double>(0.6));
    CHECK(cap.heads[1].mechanism == Mechanism::ConfigEdit);
}

TEST_CASE("nozzle size: a registered SET_NOZZLE_DIAMETER covers extruder only", "[nozzle_size]") {
    PrinterInputs in = mainline({0.4, 0.6});
    in.size_command = CommandProbe::Present;
    const Capability cap = nozzle_capability(in);
    REQUIRE(cap.heads.size() == 2);
    CHECK(cap.heads[0].mechanism == Mechanism::KlipperCommand);
    CHECK(cap.heads[0].settable);
    CHECK_FALSE(cap.heads[0].restart_required);
    CHECK(cap.heads[1].mechanism == Mechanism::ConfigEdit);
    CHECK(cap.heads[1].restart_required);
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

TEST_CASE("nozzle size: every head offers the flow types, kept by HelixScreen off a vendor head",
          "[nozzle_size]") {
    for (PrinterInputs in : {mainline({0.4}), k2_like_inputs()}) {
        const auto head = nozzle_capability(in).heads[0];
        CHECK(head.flow_variants == std::vector<std::string>{"Standard", "High Flow"});
        // Nobody has said: the head reads as unknown, not as Standard.
        CHECK(head.flow_current.empty());
        CHECK(head.flow_changeable);
    }
    PrinterInputs high = mainline({0.4});
    high.stored_volume_types = {"high_flow"};
    CHECK(nozzle_capability(high).heads[0].flow_current == "High Flow");
    // A supervised config cannot be edited, but the flow type is not in it.
    high.config_supervised = true;
    CHECK(nozzle_capability(high).heads[0].flow_changeable);
}

TEST_CASE("nozzle size: a flow type the firmware reports wins over the stored one",
          "[nozzle_size]") {
    PrinterInputs in = mainline({0.4, 0.4});
    in.stored_volume_types = {"high_flow", "high_flow"};
    in.live_volume_types = {"standard", ""};
    CHECK(head_volume_type(in, 0) == "standard");
    CHECK(head_volume_type(in, 1) == "high_flow");
    CHECK(head_volume_type(in, 2).empty());
    CHECK(head_volume_type(mainline({0.4}), 0).empty());
    CHECK(resolve_volume_type("", "").empty());
    CHECK(resolve_volume_type("", "standard") == "standard");
}

TEST_CASE("nozzle size: lane tools on one extruder are one head", "[nozzle_size]") {
    PrinterInputs in = mainline({0.6});
    const std::vector<std::string> lanes = {"extruder", "extruder", "extruder", "extruder"};
    REQUIRE(nozzle_capability(in).heads.size() == 1);
    for (int tool = 0; tool < 4; ++tool) {
        CHECK(head_nozzle_for_tool(in, lanes, tool) == std::optional<double>(0.6));
    }
    CHECK_FALSE(head_nozzle_for_tool(in, lanes, 4).has_value());
}

TEST_CASE("nozzle size: each tool of a changer resolves to its own extruder", "[nozzle_size]") {
    PrinterInputs in = mainline({0.4, 0.6});
    const std::vector<std::string> heads = {"extruder", "extruder1"};
    CHECK(head_nozzle_for_tool(in, heads, 1) == std::optional<double>(0.6));
    CHECK(head_nozzle_for_tool(in, {}, 1) == std::optional<double>(0.6));
    CHECK_FALSE(head_nozzle_for_tool(in, {"", "extruder1"}, 0).has_value());
}

TEST_CASE("nozzle size: a firmware-supervised config is read-only", "[nozzle_size]") {
    PrinterInputs in = mainline({0.4});
    in.config_supervised = true;
    const Capability cap = nozzle_capability(in);
    REQUIRE(cap.heads.size() == 1);
    CHECK(cap.heads[0].mechanism == Mechanism::None);
    CHECK_FALSE(cap.heads[0].settable);
    CHECK(cap.heads[0].current == std::optional<double>(0.4));
}

TEST_CASE("nozzle size: a live diameter beats the config", "[nozzle_size]") {
    PrinterInputs in = mainline({0.4, 0.4});
    in.live_diameters = {std::nullopt, 0.8};
    CHECK(head_nozzle(in, 0) == std::optional<double>(0.4));
    CHECK(head_nozzle(in, 1) == std::optional<double>(0.8));
    CHECK(nozzle_capability(in).heads[1].current == std::optional<double>(0.8));
}

TEST_CASE("nozzle size: a live NaN, zero or negative is ignored", "[nozzle_size]") {
    PrinterInputs in = mainline({0.4, 0.4, 0.4});
    in.live_diameters = {std::numeric_limits<double>::quiet_NaN(), 0.0, -0.6};
    for (int tool = 0; tool < 3; ++tool) {
        CHECK(head_nozzle(in, tool) == std::optional<double>(0.4));
    }
}

TEST_CASE("nozzle size: head_nozzle is empty for an unknown head or no data", "[nozzle_size]") {
    CHECK_FALSE(head_nozzle(PrinterInputs{}, 0).has_value());
    CHECK_FALSE(head_nozzle(mainline({0.4}), 1).has_value());
    CHECK_FALSE(head_nozzle(mainline({0.4}), -1).has_value());
}

TEST_CASE("nozzle size: resolve is the one live-over-config rule", "[nozzle_size]") {
    CHECK(resolve(0.6, 0.4) == std::optional<double>(0.6));
    CHECK(resolve(std::nullopt, 0.4) == std::optional<double>(0.4));
    CHECK(resolve(0.0, 0.4) == std::optional<double>(0.4));
    CHECK(resolve(0.6, std::nullopt) == std::optional<double>(0.6));
    CHECK_FALSE(resolve(std::nullopt, std::nullopt).has_value());
    CHECK_FALSE(resolve(std::numeric_limits<double>::infinity(), std::nullopt).has_value());
}

namespace {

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

TEST_CASE("nozzle size plan: a config edit names the section, key and value", "[nozzle_size]") {
    const ChangePlan plan = plan_change(mainline({0.4, 0.4}), 1, 0.6);
    REQUIRE(plan.kind == ChangePlan::Kind::ConfigEdit);
    CHECK(plan.section == "extruder1");
    CHECK(plan.key == "nozzle_diameter");
    CHECK(plan.value == "0.6");
    CHECK(plan.restart_required);
}

TEST_CASE("nozzle size plan: the registered command is sent for extruder only", "[nozzle_size]") {
    PrinterInputs in = k2_like();
    in.config_diameters.push_back(0.4);
    const ChangePlan head0 = plan_change(in, 0, 0.25);
    REQUIRE(head0.kind == ChangePlan::Kind::KlipperCommand);
    CHECK(head0.gcode == "SET_NOZZLE_DIAMETER VALUE=0.25");
    CHECK_FALSE(head0.restart_required);
    CHECK(plan_change(in, 1, 0.6).kind == ChangePlan::Kind::ConfigEdit);
}

TEST_CASE("nozzle size plan: a vendor head gets the firmware's call", "[nozzle_size]") {
    const ChangePlan plan = plan_change(u1_like(), 2, 0.6);
    REQUIRE(plan.kind == ChangePlan::Kind::VendorRpc);
    CHECK(plan.method == helix::snapmaker::nozzle::kMethod);
    CHECK(plan.params["extruder"] == 2);
    CHECK(plan.params["diameter"] == 0.6);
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

TEST_CASE("nozzle size plan: refusals", "[nozzle_size]") {
    SECTION("while printing or paused") {
        for (PrinterInputs in : {mainline({0.4}), u1_like()}) {
            in.printing = true;
            CHECK(plan_change(in, 0, 0.6).kind == ChangePlan::Kind::Refused);
        }
        PrinterInputs k2 = k2_like();
        k2.printing = true;
        CHECK(plan_change(k2, 0, 0.6).kind == ChangePlan::Kind::Refused);
    }
    SECTION("a supervised config") {
        PrinterInputs in = mainline({0.4});
        in.config_supervised = true;
        const ChangePlan plan = plan_change(in, 0, 0.6);
        CHECK(plan.kind == ChangePlan::Kind::Refused);
        CHECK_FALSE(plan.reason.empty());
    }
    SECTION("a size outside the list") {
        CHECK(plan_change(mainline({0.4}), 0, 0.45).kind == ChangePlan::Kind::Refused);
        CHECK(plan_change(u1_like(), 0, 0.5).kind == ChangePlan::Kind::Refused);
    }
    SECTION("an unknown head") {
        CHECK(plan_change(mainline({0.4}), 3, 0.6).kind == ChangePlan::Kind::Refused);
        CHECK(plan_change(PrinterInputs{}, 0, 0.6).kind == ChangePlan::Kind::Refused);
    }
    SECTION("the size the head already has") {
        CHECK(plan_change(mainline({0.4}), 0, 0.4).kind == ChangePlan::Kind::Refused);
        CHECK(plan_change(u1_like(), 0, 0.4).kind == ChangePlan::Kind::Refused);
    }
}

TEST_CASE("nozzle size: the command list says whether the size command exists", "[nozzle_size]") {
    using nlohmann::json;
    CHECK(help_lists_size_command(json{{"result", {{"SET_NOZZLE_DIAMETER", "Set it"}}}}) == true);
    CHECK(help_lists_size_command(json{{"result", {{"G28", "Home"}}}}) == false);
    CHECK_FALSE(help_lists_size_command(json{{"error", "x"}}).has_value());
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

TEST_CASE("nozzle size: a head the firmware owns or whose mechanism is unknown is read-only",
          "[nozzle_size]") {
    SECTION("a live diameter with no command and no vendor record") {
        PrinterInputs in = mainline({0.4});
        in.live_diameters = {0.4};
        const HeadCapability head = nozzle_capability(in).heads[0];
        CHECK(head.mechanism == Mechanism::None);
        CHECK_FALSE(head.settable);
        CHECK_FALSE(head.read_only_reason.empty());
        CHECK(plan_change(in, 0, 0.6).kind == ChangePlan::Kind::Refused);
        // The command, where there is one, still serves the head.
        in.size_command = CommandProbe::Present;
        CHECK(nozzle_capability(in).heads[0].mechanism == Mechanism::KlipperCommand);
    }
    SECTION("the command probe has not answered") {
        PrinterInputs in = mainline({0.4});
        in.size_command = CommandProbe::Unknown;
        const HeadCapability head = nozzle_capability(in).heads[0];
        CHECK_FALSE(head.settable);
        CHECK(head.read_only_reason.find("Checking") != std::string::npos);
        CHECK(plan_change(in, 0, 0.6).kind == ChangePlan::Kind::Refused);
        // A flow type is HelixScreen's own and does not wait for the probe.
        CHECK(head.flow_changeable);
    }
    SECTION("a printer with nozzle records that have not reported yet") {
        PrinterInputs in = mainline({0.4});
        in.vendor_records_pending = true;
        CHECK(nozzle_capability(in).heads[0].mechanism == Mechanism::None);
        CHECK(plan_change(in, 0, 0.6).kind == ChangePlan::Kind::Refused);
    }
    SECTION("a head with no section in the config") {
        PrinterInputs in = mainline({0.4, std::nullopt});
        in.live_diameters = {std::nullopt, std::nullopt};
        CHECK(nozzle_capability(in).heads[0].mechanism == Mechanism::ConfigEdit);
        CHECK(nozzle_capability(in).heads[1].mechanism == Mechanism::None);
        CHECK(plan_change(in, 1, 0.6).kind == ChangePlan::Kind::Refused);
    }
}

TEST_CASE("nozzle size: a flow type the printer reports is not overridden", "[nozzle_size]") {
    PrinterInputs in = mainline({0.4});
    in.live_volume_types = {"high_flow"};
    const HeadCapability head = nozzle_capability(in).heads[0];
    CHECK(head.flow_current == "High Flow");
    CHECK_FALSE(head.flow_changeable);
    CHECK_FALSE(head.flow_note.empty());
    CHECK(plan_flow_change(in, 0, "Standard").kind == ChangePlan::Kind::Refused);
}

TEST_CASE("nozzle size plan: the listed size goes out, not the requested number", "[nozzle_size]") {
    const ChangePlan plan = plan_change(mainline({0.4}), 0, 0.6 + 1e-9);
    REQUIRE(plan.kind == ChangePlan::Kind::ConfigEdit);
    CHECK(plan.value == "0.6");
}

TEST_CASE(
    "nozzle size: a runtime-only size command leaves every head on the config and the command",
    "[nozzle_size]") {
    // The command is registered for every extruder and each reports its diameter, but it
    // changes the value only until the next restart.
    PrinterInputs kalico_like = mainline({0.4, 0.4});
    kalico_like.size_command = CommandProbe::Present;
    kalico_like.size_command_runtime_only = true;
    kalico_like.live_diameters = {0.4, 0.4};
    for (const HeadCapability& head : nozzle_capability(kalico_like).heads) {
        CHECK(head.mechanism == Mechanism::ConfigAndCommand);
        CHECK(head.settable);
        CHECK_FALSE(head.restart_required);
        CHECK(head.idle_only);
    }
    // A command that saves what it sets serves its own head; another head with a live
    // diameter falls through to the config.
    PrinterInputs saving = kalico_like;
    saving.size_command_runtime_only = false;
    const Capability cap = nozzle_capability(saving);
    CHECK(cap.heads[0].mechanism == Mechanism::KlipperCommand);
    CHECK(cap.heads[1].mechanism == Mechanism::ConfigEdit);
}

namespace {
PrinterInputs kalico_inputs(std::vector<std::optional<double>> config) {
    PrinterInputs in = mainline(std::move(config));
    in.size_command = CommandProbe::Present;
    in.size_command_runtime_only = true;
    return in;
}
} // namespace

TEST_CASE("nozzle size plan: a runtime-only command is saved to the config, then sent",
          "[nozzle_size]") {
    const PrinterInputs in = kalico_inputs({0.4, 0.4});
    const ChangePlan head1 = plan_change(in, 1, 0.6);
    REQUIRE(head1.kind == ChangePlan::Kind::ConfigThenCommand);
    CHECK(head1.section == "extruder1");
    CHECK(head1.key == "nozzle_diameter");
    CHECK(head1.value == "0.6");
    // Addressed by name: the command reaches this head whichever one is active.
    CHECK(head1.gcode == "SET_NOZZLE_DIAMETER EXTRUDER=extruder1 DIAMETER=0.6");
    CHECK_FALSE(head1.restart_required);
    CHECK(plan_change(in, 0, 0.25).gcode == "SET_NOZZLE_DIAMETER EXTRUDER=extruder DIAMETER=0.25");
    // Nothing restarts, so nothing is asked.
    CHECK_FALSE(confirm_message(head1, 0.6).has_value());
}

TEST_CASE("nozzle size plan: the other two kinds of printer keep their plans", "[nozzle_size]") {
    // Mainline Klipper: no command, so the file and a restart.
    const ChangePlan mainline_plan = plan_change(mainline({0.4}), 0, 0.6);
    CHECK(mainline_plan.kind == ChangePlan::Kind::ConfigEdit);
    CHECK(mainline_plan.restart_required);
    CHECK(confirm_message(mainline_plan, 0.6).has_value());
    // A command that saves what it sets is sent alone.
    const ChangePlan saving = plan_change(k2_like_inputs(), 0, 0.6);
    CHECK(saving.kind == ChangePlan::Kind::KlipperCommand);
    CHECK(saving.gcode == "SET_NOZZLE_DIAMETER VALUE=0.6");
}

TEST_CASE("nozzle size plan: a runtime-only command never edits a config it may not or cannot",
          "[nozzle_size]") {
    PrinterInputs supervised = kalico_inputs({0.4});
    supervised.config_supervised = true;
    CHECK(plan_change(supervised, 0, 0.6).kind == ChangePlan::Kind::Refused);
    // A head with no [extruderN] section to save into.
    PrinterInputs no_section = kalico_inputs({0.4, std::nullopt});
    CHECK(plan_change(no_section, 1, 0.6).kind == ChangePlan::Kind::Refused);
    // Not while a print runs.
    PrinterInputs printing = kalico_inputs({0.4});
    printing.printing = true;
    CHECK(plan_change(printing, 0, 0.6).kind == ChangePlan::Kind::Refused);
}

TEST_CASE("nozzle size plan: a config edit waits for Klippy to be ready", "[nozzle_size]") {
    // A RESTART does not clear a shutdown, so the edit would be reverted at the timeout.
    PrinterInputs mainline_down = mainline({0.4});
    mainline_down.klippy_ready = false;
    CHECK(plan_change(mainline_down, 0, 0.6).kind == ChangePlan::Kind::Refused);
    PrinterInputs kalico_down = kalico_inputs({0.4});
    kalico_down.klippy_ready = false;
    CHECK(plan_change(kalico_down, 0, 0.6).kind == ChangePlan::Kind::Refused);
    // Ready, the same inputs plan.
    kalico_down.klippy_ready = true;
    CHECK(plan_change(kalico_down, 0, 0.6).kind == ChangePlan::Kind::ConfigThenCommand);
}

TEST_CASE("nozzle size: after a live change the live nozzle wins over the old config",
          "[nozzle_size]") {
    // configfile.settings keeps the old value until Klipper restarts.
    PrinterInputs in = kalico_inputs({0.4});
    in.live_diameters = {0.6};
    CHECK(head_nozzle(in, 0) == std::optional<double>(0.6));
    CHECK(nozzle_capability(in).heads[0].current == std::optional<double>(0.6));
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

// The inputs plan_change() refuses on come from the live printer. A host-side
// pre-print block (a forced bed mesh) homes and probes while print_stats still
// reads standby, so only the lifecycle says the job owns the toolhead; a nozzle
// change then edits printer.cfg and asks for a restart under the homing.
TEST_CASE("nozzle size: a job still preparing holds the machine for a nozzle change",
          "[nozzle_size][job_holds_machine]") {
    LVGLTestFixture fx;
    helix::PrinterState state;
    state.init_subjects(false);

    state.update_from_status(nlohmann::json{{"print_stats", {{"state", "standby"}}}});
    state.print_state().set_print_start_state(helix::PrintStartPhase::BED_MESH, "", 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(state.print_state().get_print_lifecycle() == PrintState::Preparing);
    REQUIRE(inputs_from_state(state).printing);

    state.print_state().set_print_start_state(helix::PrintStartPhase::IDLE, "", 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK_FALSE(inputs_from_state(state).printing);
}
