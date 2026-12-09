// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_toolchanger_assign_sequence.cpp
 * @brief The ASSIGN_TOOL commands a tool remap sends leave klipper-toolchanger
 *        with every tool's own number assigned (prestonbrown/helixscreen#2297).
 *
 * klipper-toolchanger's assign_tool() deletes the entry under the tool's
 * previous number whichever tool that entry holds. A tool whose number another
 * tool has taken therefore deletes that tool's entry when it is assigned, and
 * the number is left unassigned while the status listing still shows it. The
 * next pickup of the tool owning that number runs
 * `VERIFY_TOOL_DETECTED T={tool.tool_number}` and fails with
 * "Tool #n is not assigned".
 *
 * Run with: ./build/bin/helix-tests "[2297]"
 */

#include "ui_print_start_controller.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/print_start_controller_test_access.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "print_start_checks.h"
#include "printer_state.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

/// A tool's object suffix ("T2") and the number its [tool] section configures.
using ToolSpec = std::vector<std::pair<std::string, int>>;

ToolSpec numbered_tools(int tool_count) {
    ToolSpec tools;
    for (int i = 0; i < tool_count; ++i) {
        tools.emplace_back("T" + std::to_string(i), i);
    }
    return tools;
}

/// klipper-toolchanger's tool.assign_tool() + toolchanger.assign_tool(), line
/// for line, including the unconditional delete of the previous number's entry.
class FakeToolchangerFirmware {
  public:
    explicit FakeToolchangerFirmware(const ToolSpec& tools) {
        for (const auto& [suffix, number] : tools) {
            const std::string name = "tool " + suffix;
            own_number_[name] = -1;
            if (number >= 0) {
                assign(name, number);
            }
        }
    }

    /// Runs one script: each ASSIGN_TOOL line in order, anything else ignored.
    void run(const std::string& script) {
        scripts.push_back(script);
        size_t begin = 0;
        while (begin <= script.size()) {
            size_t end = script.find('\n', begin);
            if (end == std::string::npos) {
                end = script.size();
            }
            run_line(script.substr(begin, end - begin));
            begin = end + 1;
        }
    }

    /// The toolchanger object's status, as Moonraker delivers it.
    json status() const {
        return json{
            {"toolchanger", {{"tool_numbers", tool_numbers_}, {"tool_names", tool_names_}}}};
    }

    /// Number -> the tool `T<n>` selects, from the lookup table.
    std::map<int, std::string> lookup() const {
        return tools_;
    }

    /// The tools whose own tool_number the lookup table does not resolve to
    /// themselves: each fails VERIFY_TOOL_DETECTED T={tool.tool_number}.
    std::vector<std::string> tools_failing_verify() const {
        std::vector<std::string> failing;
        for (const auto& [name, number] : own_number_) {
            const auto it = tools_.find(number);
            if (number >= 0 && (it == tools_.end() || it->second != name)) {
                failing.push_back(name);
            }
        }
        return failing;
    }

    std::vector<std::string> scripts; ///< every script run, as sent

  private:
    void run_line(const std::string& g) {
        static const std::string kHead = "ASSIGN_TOOL TOOL=\"";
        if (g.rfind(kHead, 0) != 0) {
            return;
        }
        const size_t name_end = g.find('"', kHead.size());
        REQUIRE(name_end != std::string::npos);
        const size_t n_pos = g.find(" N=", name_end);
        REQUIRE(n_pos != std::string::npos);
        const std::string name = g.substr(kHead.size(), name_end - kHead.size());
        REQUIRE(own_number_.count(name) == 1);
        assign(name, std::atoi(g.c_str() + n_pos + 3));
    }

    void assign(const std::string& name, int number) {
        const int prev = own_number_[name];
        own_number_[name] = number;
        if (tools_.count(prev) != 0) {
            tools_.erase(prev);
            tool_numbers_.erase(std::find(tool_numbers_.begin(), tool_numbers_.end(), prev));
            tool_names_.erase(std::find(tool_names_.begin(), tool_names_.end(), name));
        }
        tools_[number] = name;
        const auto pos = std::lower_bound(tool_numbers_.begin(), tool_numbers_.end(), number);
        const auto at = pos - tool_numbers_.begin();
        tool_numbers_.insert(pos, number);
        tool_names_.insert(tool_names_.begin() + at, name);
    }

    std::map<int, std::string> tools_;
    std::map<std::string, int> own_number_;
    std::vector<int> tool_numbers_;
    std::vector<std::string> tool_names_;
};

/// A klipper-toolchanger backend whose G-code reaches a FakeToolchangerFirmware.
class FirmwareBackedToolChanger : public AmsBackendToolChanger {
  public:
    explicit FirmwareBackedToolChanger(const ToolSpec& tools)
        : AmsBackendToolChanger(nullptr, nullptr), firmware(tools) {
        std::vector<std::string> names;
        for (const auto& tool : tools) {
            names.push_back(tool.first);
        }
        set_discovered_tools(std::move(names));
        running_ = true;
        echo();
    }
    explicit FirmwareBackedToolChanger(int tool_count)
        : FirmwareBackedToolChanger(numbered_tools(tool_count)) {}
    ~FirmwareBackedToolChanger() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Klipper's status frame after what was sent so far.
    void echo() {
        handle_status_update(json{{"method", "notify_status_update"},
                                  {"params", json::array({firmware.status(), 0.0})}});
    }

    AmsError execute_gcode(const std::string& gcode) override {
        firmware.run(gcode);
        return AmsErrorHelper::success();
    }

    FakeToolchangerFirmware firmware;
};

std::map<int, std::string> identity_lookup(int tool_count) {
    std::map<int, std::string> table;
    for (int i = 0; i < tool_count; ++i) {
        table[i] = "tool T" + std::to_string(i);
    }
    return table;
}

/// A print start's context on a backend whose lanes each answer to one tool:
/// each used tool has a mapping row, a user pick where @p picks names one and
/// otherwise the seed that follows the printer's @p routed table.
PrintStartContext one_tool_lanes(const std::set<int>& tools_used, const std::map<int, int>& picks,
                                 std::vector<int> routed = {0, 1, 2, 3}) {
    PrintStartContext ctx;
    ctx.lane_answers_to_one_tool = true;
    ctx.tools_used = tools_used;
    for (const int tool : tools_used) {
        ToolMapping row;
        row.tool_index = tool;
        row.mapped_backend = 0;
        if (const auto pick = picks.find(tool); pick != picks.end()) {
            row.mapped_slot = pick->second;
            row.user_picked = true;
        } else {
            row.mapped_slot = routed[static_cast<size_t>(tool)];
            row.reason = ToolMapping::MatchReason::FIRMWARE_MAPPING;
        }
        ctx.mappings.push_back(row);
    }
    ctx.routed_tool_lanes = std::move(routed);
    return ctx;
}

} // namespace

TEST_CASE("toolchanger: a swap at print start assigns both numbers", "[toolchanger][2297]") {
    FirmwareBackedToolChanger backend(4);

    // The print start's send loop: T0 onto lane 1, then T1 onto lane 0, with
    // no status frame between the two sends.
    REQUIRE(backend.set_tool_mapping(0, 1).success());
    REQUIRE(backend.set_tool_mapping(1, 0).success());
    backend.echo();

    CHECK(backend.firmware.tools_failing_verify().empty());
    const std::map<int, std::string> want{
        {0, "tool T1"}, {1, "tool T0"}, {2, "tool T2"}, {3, "tool T3"}};
    CHECK(backend.firmware.lookup() == want);
    CHECK(backend.get_tool_mapping() == std::vector<int>{1, 0, 2, 3});
    // Each remap went out as one script, so nothing ran between its lines.
    CHECK(backend.firmware.scripts.size() == 2);
}

TEST_CASE("toolchanger: a remapped print's restore leaves every tool its own number",
          "[toolchanger][2297]") {
    LVGLTestFixture fx;
    ConfigDirGuard config_dir{"toolchanger_assign_restore"};
    AmsState::instance().init_subjects(true);
    auto owned = std::make_unique<FirmwareBackedToolChanger>(4);
    auto* backend = owned.get();
    AmsState::instance().set_backend(std::move(owned));

    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState ps;
    ps.init_subjects(false);
    MoonrakerAPIMock api{client, ps};
    {
        ui::PrintStartController controller{ps, &api};
        ps.set_klippy_state_sync(KlippyState::READY);
        helix::ui::UpdateQueue::instance().drain();

        // The print: its file's T0 printed on lane 2.
        PrintStartControllerTestAccess::seed_saved_mapping(controller, {0, 1, 2, 3});
        REQUIRE(backend->set_tool_mapping(0, 2).success());
        backend->echo();
        CHECK(backend->firmware.tools_failing_verify().empty());

        // The print's end.
        PrintStartControllerTestAccess::restore(controller);
        backend->echo();

        CHECK(backend->firmware.tools_failing_verify().empty());
        CHECK(backend->firmware.lookup() == identity_lookup(4));
        CHECK(backend->get_tool_mapping() == std::vector<int>{0, 1, 2, 3});

        // The print start asks the same backend whether a lane takes one tool.
        const PrintStartContext ctx = PrintStartControllerTestAccess::gather(controller);
        CHECK(ctx.lane_answers_to_one_tool);
        CHECK(ctx.routed_tool_lanes == std::vector<int>{0, 1, 2, 3});
        helix::ui::UpdateQueue::instance().drain();
    }
    AmsState::instance().set_backend(nullptr);
    helix::ui::UpdateQueue::instance().drain();
    StaticPanelRegistry::instance().destroy_all();
}

TEST_CASE("toolchanger: a mapping reset leaves every tool its own number", "[toolchanger][2297]") {
    FirmwareBackedToolChanger backend(4);
    REQUIRE(backend.set_tool_mapping(0, 2).success());
    REQUIRE(backend.set_tool_mapping(1, 3).success());
    backend.echo();

    REQUIRE(backend.reset_tool_mappings().success());
    backend.echo();

    CHECK(backend.firmware.tools_failing_verify().empty());
    CHECK(backend.firmware.lookup() == identity_lookup(4));
}

TEST_CASE("toolchanger: gapped tool numbers remap and reset through the firmware",
          "[toolchanger][2297]") {
    // [tool T0] tool_number 0, [tool T2] 2, [tool T3] 3: slots 0, 1, 2.
    FirmwareBackedToolChanger backend(ToolSpec{{"T0", 0}, {"T2", 2}, {"T3", 3}});
    REQUIRE(backend.get_tool_mapping() == std::vector<int>{0, -1, 1, 2});

    REQUIRE(backend.set_tool_mapping(0, 2).success()); // the file's T0 on tool T3
    backend.echo();
    CHECK(backend.firmware.tools_failing_verify().empty());
    CHECK(backend.firmware.lookup() ==
          std::map<int, std::string>{{0, "tool T3"}, {2, "tool T2"}, {3, "tool T0"}});

    REQUIRE(backend.reset_tool_mappings().success());
    backend.echo();
    CHECK(backend.firmware.tools_failing_verify().empty());
    CHECK(backend.firmware.lookup() ==
          std::map<int, std::string>{{0, "tool T0"}, {2, "tool T2"}, {3, "tool T3"}});
}

TEST_CASE("toolchanger: a tool parked on the spare number is no row of the map",
          "[toolchanger][2297]") {
    FirmwareBackedToolChanger backend(4);
    // A status frame between a plan's first line and the rest.
    backend.firmware.run("ASSIGN_TOOL TOOL=\"tool T2\" N=1000");
    backend.echo();
    CHECK(backend.get_tool_mapping() == std::vector<int>{0, 1, -1, 3});
    // Nor a number a remap may target.
    CHECK_FALSE(backend.can_set_tool_mapping(1000, 0).success());
}

TEST_CASE("toolchanger: a remap that leaves two file tools on one toolhead is refused",
          "[toolchanger][2297]") {
    FirmwareBackedToolChanger backend(4);
    CHECK(backend.lane_answers_to_one_tool());

    SECTION("two tools picked onto one lane") {
        const auto ctx = one_tool_lanes({0, 1}, {{0, 2}, {1, 2}});
        CHECK(gate_shared_lane_remap(ctx).verdict == CheckResult::Verdict::Block);
    }
    SECTION("one tool picked onto the lane another file tool routes to") {
        const auto ctx = one_tool_lanes({0, 1}, {{0, 1}});
        CHECK(gate_shared_lane_remap(ctx).verdict == CheckResult::Verdict::Block);
    }
    SECTION("a swap, and a pick onto a lane the file does not use") {
        CHECK(gate_shared_lane_remap(one_tool_lanes({0, 1}, {{0, 1}, {1, 0}})).verdict ==
              CheckResult::Verdict::Pass);
        CHECK(gate_shared_lane_remap(one_tool_lanes({0, 1}, {{0, 2}})).verdict ==
              CheckResult::Verdict::Pass);
    }
    SECTION("a pick onto its own number's lane, on a table a swap already moved") {
        // Live table T0 -> lane 1, T1 -> lane 0; the user puts T0 on lane 0.
        const auto ctx = one_tool_lanes({0, 1}, {{0, 0}}, {1, 0, 2, 3});
        CHECK(gate_shared_lane_remap(ctx).verdict == CheckResult::Verdict::Block);
    }
    SECTION("a pick on gapped numbers lands on the lane another used tool routes to") {
        // T0, T2, T3 on lanes 0, 1, 2; the user puts T2 on lane 2, T3's.
        const auto ctx = one_tool_lanes({2, 3}, {{2, 2}}, {0, -1, 1, 2});
        CHECK(gate_shared_lane_remap(ctx).verdict == CheckResult::Verdict::Block);
    }
    SECTION("a reprint writes no table, so its seed is no shared lane") {
        auto ctx = one_tool_lanes({0, 1}, {{0, 2}, {1, 2}});
        ctx.start_sends_tool_table = false;
        CHECK(gate_shared_lane_remap(ctx).verdict == CheckResult::Verdict::Pass);
    }
    SECTION("a lane-multiplexing backend feeds one lane to both") {
        auto ctx = one_tool_lanes({0, 1}, {{0, 2}, {1, 2}});
        ctx.lane_answers_to_one_tool = false;
        CHECK(gate_shared_lane_remap(ctx).verdict == CheckResult::Verdict::Pass);
    }
}

TEST_CASE("toolchanger: a number given to a tool with none leaves its holder selectable",
          "[toolchanger][2297]") {
    // T2 has no tool_number of its own, so it has no number to give back.
    FirmwareBackedToolChanger backend(ToolSpec{{"T0", 0}, {"T1", 1}, {"T2", -1}});
    REQUIRE(backend.set_tool_mapping(0, 2).success());
    backend.echo();
    CHECK(backend.firmware.tools_failing_verify().empty());
    CHECK(backend.firmware.lookup().at(0) == "tool T2");
}

TEST_CASE("toolchanger: two holders parked in one batch take different spare numbers",
          "[toolchanger][2297]") {
    // T2 and T3 have no tool_number of their own; each takes a number in turn,
    // with no status frame between the two sends.
    FirmwareBackedToolChanger backend(ToolSpec{{"T0", 0}, {"T1", 1}, {"T2", -1}, {"T3", -1}});
    REQUIRE(backend.set_tool_mapping(0, 2).success());
    REQUIRE(backend.set_tool_mapping(1, 3).success());
    backend.echo();
    CHECK(backend.firmware.tools_failing_verify().empty());
    CHECK(backend.firmware.lookup().at(0) == "tool T2");
    CHECK(backend.firmware.lookup().at(1) == "tool T3");
}
