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

/// The command is registered for every extruder but changes the value only until the next
/// restart.
PrinterInputs kalico_like(std::vector<std::optional<double>> config) {
    PrinterInputs in = mainline(std::move(config));
    in.size_command = CommandProbe::Present;
    in.size_command_runtime_only = true;
    return in;
}

template <typename F> PrinterInputs with(PrinterInputs in, F&& change) {
    change(in);
    return in;
}

} // namespace

TEST_CASE("nozzle size: a finite positive live diameter beats the config", "[nozzle_size]") {
    constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
    constexpr double kInf = std::numeric_limits<double>::infinity();
    struct Row {
        const char* name;
        std::optional<double> live, config, expected;
    };
    const Row rows[] = {
        {"live wins", 0.6, 0.4, 0.6},
        {"no live", std::nullopt, 0.4, 0.4},
        {"zero live", 0.0, 0.4, 0.4},
        {"negative live", -0.6, 0.4, 0.4},
        {"NaN live", kNan, 0.4, 0.4},
        {"live only", 0.6, std::nullopt, 0.6},
        {"infinite, no config", kInf, std::nullopt, std::nullopt},
        {"neither", std::nullopt, std::nullopt, std::nullopt},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(resolve(row.live, row.config) == row.expected);
    }

    // head_nozzle applies the same rule head by head.
    PrinterInputs in = mainline({0.4, 0.4});
    in.live_diameters = {std::nullopt, 0.8};
    CHECK(head_nozzle(in, 0) == std::optional<double>(0.4));
    CHECK(head_nozzle(in, 1) == std::optional<double>(0.8));
    CHECK(nozzle_capability(in).heads[1].current == std::optional<double>(0.8));
    CHECK_FALSE(head_nozzle(in, 2).has_value());
    CHECK_FALSE(head_nozzle(in, -1).has_value());
    CHECK_FALSE(head_nozzle(PrinterInputs{}, 0).has_value());
}

TEST_CASE("nozzle size: the printer's inputs decide how each head's size changes",
          "[nozzle_size]") {
    using M = Mechanism;
    struct Head {
        M mechanism;
        bool settable, restart;
        double current;
    };
    struct Row {
        const char* name;
        PrinterInputs in;
        std::vector<Head> heads;
    };
    const Row rows[] = {
        {"mainline", mainline({0.4}), {{M::ConfigEdit, true, true, 0.4}}},
        {"two extruders",
         mainline({0.4, 0.6}),
         {{M::ConfigEdit, true, true, 0.4}, {M::ConfigEdit, true, true, 0.6}}},
        {"a saving command covers extruder only",
         with(mainline({0.4, 0.6}), [](auto& in) { in.size_command = CommandProbe::Present; }),
         {{M::KlipperCommand, true, false, 0.4}, {M::ConfigEdit, true, true, 0.6}}},
        {"a saving command, other head live",
         with(mainline({0.4, 0.4}),
              [](auto& in) {
                  in.size_command = CommandProbe::Present;
                  in.live_diameters = {0.4, 0.4};
              }),
         {{M::KlipperCommand, true, false, 0.4}, {M::ConfigEdit, true, true, 0.4}}},
        {"a runtime-only command",
         with(kalico_like({0.4, 0.4}), [](auto& in) { in.live_diameters = {0.4, 0.4}; }),
         {{M::ConfigAndCommand, true, false, 0.4}, {M::ConfigAndCommand, true, false, 0.4}}},
        {"a supervised config",
         with(mainline({0.4}), [](auto& in) { in.config_supervised = true; }),
         {{M::None, false, false, 0.4}}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const Capability cap = nozzle_capability(row.in);
        REQUIRE(cap.heads.size() == row.heads.size());
        for (size_t i = 0; i < row.heads.size(); ++i) {
            CAPTURE(i);
            const HeadCapability& h = cap.heads[i];
            CHECK(h.extruder_index == static_cast<int>(i));
            CHECK(h.extruder == (i == 0 ? "extruder" : "extruder1"));
            CHECK(h.current == std::optional<double>(row.heads[i].current));
            CHECK(h.mechanism == row.heads[i].mechanism);
            CHECK(h.settable == row.heads[i].settable);
            CHECK(h.restart_required == row.heads[i].restart);
            if (h.settable) {
                CHECK(h.idle_only);
                CHECK(h.choices == std::vector<double>(kCommonSizes.begin(), kCommonSizes.end()));
            }
        }
    }
}

TEST_CASE("nozzle size plan: each kind of printer gets its own change", "[nozzle_size]") {
    using Kind = ChangePlan::Kind;
    struct Row {
        const char* name;
        PrinterInputs in;
        int head;
        double asked;
        Kind kind;
        const char* section;
        const char* value;
        const char* gcode;
        bool restart, confirm;
    };
    const Row rows[] = {
        {"config edit", mainline({0.4, 0.4}), 1, 0.6, Kind::ConfigEdit, "extruder1", "0.6", "",
         true, true},
        // The listed size goes out, not the requested number.
        {"nearly a listed size", mainline({0.4}), 0, 0.6 + 1e-9, Kind::ConfigEdit, "extruder",
         "0.6", "", true, true},
        {"a saving command", with(k2_like(), [](auto& in) { in.config_diameters = {0.4, 0.4}; }), 0,
         0.25, Kind::KlipperCommand, "", "", "SET_NOZZLE_DIAMETER VALUE=0.25", false, true},
        {"past a saving command's head",
         with(k2_like(), [](auto& in) { in.config_diameters = {0.4, 0.4}; }), 1, 0.6,
         Kind::ConfigEdit, "extruder1", "0.6", "", true, true},
        // Addressed by name: the command reaches this head whichever one is active.
        {"runtime-only, second head", kalico_like({0.4, 0.4}), 1, 0.6, Kind::ConfigThenCommand,
         "extruder1", "0.6", "SET_NOZZLE_DIAMETER EXTRUDER=extruder1 DIAMETER=0.6", false, false},
        {"runtime-only, first head", kalico_like({0.4, 0.4}), 0, 0.25, Kind::ConfigThenCommand,
         "extruder", "0.25", "SET_NOZZLE_DIAMETER EXTRUDER=extruder DIAMETER=0.25", false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const ChangePlan plan = plan_change(row.in, row.head, row.asked);
        REQUIRE(plan.kind == row.kind);
        CHECK(plan.section == row.section);
        CHECK(plan.value == row.value);
        CHECK(plan.key == (*row.section ? "nozzle_diameter" : ""));
        CHECK(plan.gcode == row.gcode);
        CHECK(plan.restart_required == row.restart);
        CHECK(confirm_message(plan, row.asked).has_value() == row.confirm);
    }

    const ChangePlan vendor = plan_change(u1_like(), 2, 0.6);
    REQUIRE(vendor.kind == Kind::VendorRpc);
    CHECK(vendor.method == helix::snapmaker::nozzle::kMethod);
    CHECK(vendor.params["extruder"] == 2);
    CHECK(vendor.params["diameter"] == 0.6);
}

TEST_CASE("nozzle size plan: refusals", "[nozzle_size]") {
    const auto printing = [](auto& in) { in.printing = true; };
    const auto supervised = [](auto& in) { in.config_supervised = true; };
    // A RESTART does not clear a shutdown, so an edit would be reverted at the timeout.
    const auto not_ready = [](auto& in) { in.klippy_ready = false; };
    struct Row {
        const char* name;
        PrinterInputs in;
        int head;
        double size;
    };
    const Row rows[] = {
        {"printing, config", with(mainline({0.4}), printing), 0, 0.6},
        {"printing, vendor", with(u1_like(), printing), 0, 0.6},
        {"printing, command", with(k2_like(), printing), 0, 0.6},
        {"printing, runtime-only", with(kalico_like({0.4}), printing), 0, 0.6},
        {"supervised config", with(mainline({0.4}), supervised), 0, 0.6},
        {"supervised, runtime-only", with(kalico_like({0.4}), supervised), 0, 0.6},
        {"runtime-only, no section", kalico_like({0.4, std::nullopt}), 1, 0.6},
        {"Klippy down, config", with(mainline({0.4}), not_ready), 0, 0.6},
        {"Klippy down, runtime-only", with(kalico_like({0.4}), not_ready), 0, 0.6},
        {"size outside the list", mainline({0.4}), 0, 0.45},
        {"size outside the vendor list", u1_like(), 0, 0.5},
        {"unknown head", mainline({0.4}), 3, 0.6},
        {"no heads", PrinterInputs{}, 0, 0.6},
        {"the size it has, config", mainline({0.4}), 0, 0.4},
        {"the size it has, vendor", u1_like(), 0, 0.4},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const ChangePlan plan = plan_change(row.in, row.head, row.size);
        CHECK(plan.kind == ChangePlan::Kind::Refused);
        CHECK_FALSE(confirm_message(plan, row.size).has_value());
    }
    CHECK_FALSE(plan_change(with(mainline({0.4}), supervised), 0, 0.6).reason.empty());
}

TEST_CASE("nozzle size: a head the firmware owns or whose mechanism is unknown is read-only",
          "[nozzle_size]") {
    struct Row {
        const char* name;
        PrinterInputs in;
        int head;
    };
    const auto live = [](auto& in) { in.live_diameters = {0.4}; };
    const Row rows[] = {
        {"a live diameter, no command or vendor record", with(mainline({0.4}), live), 0},
        {"the command probe has not answered",
         with(mainline({0.4}), [](auto& in) { in.size_command = CommandProbe::Unknown; }), 0},
        {"nozzle records not reported yet",
         with(mainline({0.4}), [](auto& in) { in.vendor_records_pending = true; }), 0},
        {"no section in the config",
         with(mainline({0.4, std::nullopt}),
              [](auto& in) { in.live_diameters = {std::nullopt, std::nullopt}; }),
         1},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const HeadCapability head = nozzle_capability(row.in).heads.at(row.head);
        CHECK(head.mechanism == Mechanism::None);
        CHECK_FALSE(head.settable);
        CHECK(plan_change(row.in, row.head, 0.6).kind == ChangePlan::Kind::Refused);
    }
    CHECK_FALSE(nozzle_capability(rows[0].in).heads[0].read_only_reason.empty());
    const HeadCapability checking = nozzle_capability(rows[1].in).heads[0];
    CHECK(checking.read_only_reason.find("Checking") != std::string::npos);
    // A flow type is HelixScreen's own and does not wait for the probe.
    CHECK(checking.flow_changeable);
    CHECK(nozzle_capability(rows[3].in).heads[0].mechanism == Mechanism::ConfigEdit);
    // The command, where there is one, still serves a head with a live diameter.
    PrinterInputs in = rows[0].in;
    in.size_command = CommandProbe::Present;
    CHECK(nozzle_capability(in).heads[0].mechanism == Mechanism::KlipperCommand);
}

TEST_CASE("nozzle size: flow types come from the firmware, else from HelixScreen",
          "[nozzle_size]") {
    for (PrinterInputs in : {mainline({0.4}), k2_like()}) {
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

    PrinterInputs in = mainline({0.4, 0.4});
    in.stored_volume_types = {"high_flow", "high_flow"};
    in.live_volume_types = {"standard", ""};
    CHECK(head_volume_type(in, 0) == "standard");
    CHECK(head_volume_type(in, 1) == "high_flow");
    CHECK(head_volume_type(in, 2).empty());
    CHECK(head_volume_type(mainline({0.4}), 0).empty());
    CHECK(resolve_volume_type("", "").empty());
    CHECK(resolve_volume_type("", "standard") == "standard");

    // A type the printer reports is not overridden.
    in = mainline({0.4});
    in.live_volume_types = {"high_flow"};
    const HeadCapability head = nozzle_capability(in).heads[0];
    CHECK(head.flow_current == "High Flow");
    CHECK_FALSE(head.flow_changeable);
    CHECK_FALSE(head.flow_note.empty());
    CHECK(plan_flow_change(in, 0, "Standard").kind == ChangePlan::Kind::Refused);
}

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
