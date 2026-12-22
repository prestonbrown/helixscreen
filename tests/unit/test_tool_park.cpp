// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tool_park.cpp
 * @brief Docking the mounted tool is a backend capability (prestonbrown/helixscreen#1784).
 *
 * The U1 calls it "Detach Toolhead" and sends PARK_EXTRUDER; klipper-toolchanger
 * unmounts with UNSELECT_TOOL. Everything else answers unsupported, and the
 * home tool switcher offers Park only where the backend says it can.
 */

#include "../helix_test_fixture.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_tool_park.h"
#include "core/update_queue.h"
#include "toolchanger_addon.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

/// Real U1 backend with its gcode captured. api_ stays null, so the print gate
/// passes (unknown print state is not blocked) and only the command is asserted.
class ParkingSnapmaker : public AmsBackendSnapmaker {
  public:
    ParkingSnapmaker() : AmsBackendSnapmaker(nullptr, nullptr) {
        running_.store(true);
    }

    std::vector<std::string> sent;

    AmsError execute_gcode(const std::string& gcode) override {
        sent.push_back(gcode);
        return AmsErrorHelper::success();
    }

    void mount(int tool) {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.current_tool = tool;
    }
};

/// Real klipper-toolchanger backend with its gcode captured and acked at once.
class ParkingToolChanger : public AmsBackendToolChanger {
  public:
    explicit ParkingToolChanger(int tool_count) : AmsBackendToolChanger(nullptr, nullptr) {
        std::vector<std::string> names;
        for (int i = 0; i < tool_count; ++i) {
            names.push_back("T" + std::to_string(i));
        }
        set_discovered_tools(std::move(names));
        running_ = true;
    }

    ~ParkingToolChanger() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    std::vector<std::string> sent;

    AmsError execute_gcode(const std::string& gcode) override {
        sent.push_back(gcode);
        return AmsErrorHelper::success();
    }
    AmsError execute_gcode(const std::string& gcode,
                           helix::SharedCallback<void()> on_complete) override {
        sent.push_back(gcode);
        if (on_complete) {
            on_complete();
        }
        return AmsErrorHelper::success();
    }
    // A dispatch that unwinds on a rejection sends through this form.
    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> on_complete,
                           helix::SharedCallback<void(const MoonrakerError&)> /*on_error*/,
                           bool /*silent*/) override {
        return execute_gcode(gcode, std::move(on_complete));
    }

    void mount(int tool) {
        handle_status_update(
            json{{"method", "notify_status_update"},
                 {"params",
                  json::array({json{{"toolchanger", {{"status", "ready"}, {"tool_number", tool}}}},
                               0.0})}});
    }
};

} // namespace

namespace {

/// Park with @p tool mounted sends @p command; with none mounted it sends nothing.
template <typename Backend> void check_park(Backend& backend, int tool, const char* command) {
    CHECK(backend.supports_tool_park());
    backend.mount(tool);
    CHECK(backend.park_active_tool().success());
    CHECK(backend.sent == std::vector<std::string>{command});

    backend.sent.clear();
    backend.mount(-1);
    CHECK(backend.park_active_tool().result == AmsResult::WRONG_STATE);
    CHECK(backend.sent.empty());
}

} // namespace

TEST_CASE("each firmware parks a mounted tool with its own command",
          "[ams][snapmaker][toolchanger][1784]") {
    HelixTestFixture fixture;
    ParkingSnapmaker u1;
    check_park(u1, 2, "PARK_EXTRUDER");
    // The unmount Unload sends, naming no tool: whatever is on the carriage goes back.
    ParkingToolChanger changer(4);
    check_park(changer, 1, "UNSELECT_TOOL");
}

TEST_CASE("a changer's own unmount command parks; without one, nothing can",
          "[ams][toolchanger][1784]") {
    HelixTestFixture fixture;

    SECTION("an unmount command is the park") {
        ParkingToolChanger backend(4);
        toolchanger_addon::ToolCommands commands;
        commands.present = true;
        commands.provider_name = "test";
        commands.select_prefix = "T";
        commands.unselect = "DROP_TOOL";
        backend.set_tool_commands(commands);
        backend.mount(0);

        CHECK(backend.supports_tool_park());
        CHECK(backend.park_active_tool().success());
        CHECK(backend.sent == std::vector<std::string>{"DROP_TOOL"});
    }
    SECTION("swap commands with no unmount cannot park") {
        ParkingToolChanger backend(4);
        toolchanger_addon::ToolCommands commands;
        commands.present = true;
        commands.provider_name = "test";
        commands.select_prefix = "T";
        backend.set_tool_commands(commands);
        backend.mount(0);

        CHECK_FALSE(backend.supports_tool_park());
    }
}
