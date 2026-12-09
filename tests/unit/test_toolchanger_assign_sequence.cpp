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
#include "printer_state.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

/// klipper-toolchanger's tool.assign_tool() + toolchanger.assign_tool(), line
/// for line, including the unconditional delete of the previous number's entry.
class FakeToolchangerFirmware {
  public:
    explicit FakeToolchangerFirmware(int tool_count) {
        for (int i = 0; i < tool_count; ++i) {
            const std::string name = "tool T" + std::to_string(i);
            own_number_[name] = -1;
            assign(name, i);
        }
    }

    /// Runs every ASSIGN_TOOL in @p gcodes, in order; anything else is ignored.
    void run(const std::vector<std::string>& gcodes) {
        for (const auto& g : gcodes) {
            static const std::string kHead = "ASSIGN_TOOL TOOL=\"";
            if (g.rfind(kHead, 0) != 0) {
                continue;
            }
            const size_t name_end = g.find('"', kHead.size());
            const size_t n_pos = g.find(" N=", name_end);
            REQUIRE(name_end != std::string::npos);
            REQUIRE(n_pos != std::string::npos);
            const std::string name = g.substr(kHead.size(), name_end - kHead.size());
            REQUIRE(own_number_.count(name) == 1);
            assign(name, std::atoi(g.c_str() + n_pos + 3));
        }
    }

    /// The toolchanger object's status, as Moonraker delivers it.
    json status() const {
        return json{
            {"toolchanger", {{"tool_numbers", tool_numbers_}, {"tool_names", tool_names_}}}};
    }

    /// Tool name -> the number `T<n>` selects it by, from the lookup table.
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

  private:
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
    explicit FirmwareBackedToolChanger(int tool_count)
        : AmsBackendToolChanger(nullptr, nullptr), firmware(tool_count) {
        std::vector<std::string> names;
        for (int i = 0; i < tool_count; ++i) {
            names.push_back("T" + std::to_string(i));
        }
        set_discovered_tools(std::move(names));
        running_ = true;
        echo();
    }
    ~FirmwareBackedToolChanger() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Klipper's status frame after what was sent so far.
    void echo() {
        handle_status_update(json{{"method", "notify_status_update"},
                                  {"params", json::array({firmware.status(), 0.0})}});
    }

    AmsError execute_gcode(const std::string& gcode) override {
        firmware.run({gcode});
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
