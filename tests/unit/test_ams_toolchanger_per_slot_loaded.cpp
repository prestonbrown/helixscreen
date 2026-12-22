// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A tool changer's only load signal is toolchanger.tool_number, the tool on the
// carriage (#1199). `tool <name>.mounted` arrives on another object and is not it.

#include "ams_backend_toolchanger.h"
#include "ams_types.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;

namespace {

/// Drives the real backend's protected notify_status_update handler.
class ToolChangerLoadHelper : public helix::AmsBackendToolChanger {
  public:
    explicit ToolChangerLoadHelper(int tool_count)
        : helix::AmsBackendToolChanger(nullptr, nullptr) {
        std::vector<std::string> names;
        names.reserve(static_cast<size_t>(tool_count));
        for (int i = 0; i < tool_count; ++i) {
            names.push_back("T" + std::to_string(i));
        }
        set_discovered_tools(std::move(names));
    }

    /// Feed one notify_status_update params object.
    void feed(const json& status) {
        handle_status_update(
            json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
    }

    /// The all-tools-mounted shape our own mock emits.
    static json every_tool_mounted(int tool_count, bool mounted = true) {
        json status = json::object();
        for (int i = 0; i < tool_count; ++i) {
            status["tool T" + std::to_string(i)] = json{{"mounted", mounted}, {"active", false}};
        }
        return status;
    }
};

} // namespace

TEST_CASE("Toolchanger loads and unloads only the tool on the carriage",
          "[ams][toolchanger][1199]") {
    ToolChangerLoadHelper backend(4);
    CHECK_FALSE(backend.has_per_slot_loaded_authority());

    // -1 is klipper-toolchanger's "all tools docked".
    for (int carriage : {2, 3, -1}) {
        backend.feed(json{{"toolchanger", {{"status", "ready"}, {"tool_number", carriage}}}});
        CHECK(backend.get_current_slot() == carriage);
        CHECK(backend.is_filament_loaded() == (carriage >= 0));
        for (int i = 0; i < 4; ++i) {
            CAPTURE(carriage, i);
            const bool mounted = i == carriage;
            CHECK(backend.slot_is_actively_loaded(i) == mounted);
            CHECK(backend.get_slot_info(i).status ==
                  (mounted ? helix::SlotStatus::LOADED : helix::SlotStatus::AVAILABLE));
            CHECK(backend.can_unload_from_toolhead(i) == mounted);
            // UNSELECT_TOOL is a toolhead operation, so a docked tool has nothing to unload.
            CHECK(backend.slot_unloads_to_toolhead(i, backend.can_unload_from_toolhead(i)) ==
                  mounted);
            CHECK(backend.get_slot_info(i).is_present());
        }
    }
    CHECK_FALSE(backend.supports_lane_eject());
    CHECK_FALSE(backend.supports_force_eject());
    for (int out_of_range : {-1, 99}) {
        CHECK_FALSE(backend.slot_is_actively_loaded(out_of_range));
        CHECK_FALSE(backend.can_unload_from_toolhead(out_of_range));
    }
}

TEST_CASE("Toolchanger mounted flags never decide which tool is loaded",
          "[ams][toolchanger][1199]") {
    ToolChangerLoadHelper backend(4);
    auto check_loaded = [&](int tool) {
        for (int i = 0; i < 4; ++i) {
            CAPTURE(tool, i);
            CHECK(backend.slot_is_actively_loaded(i) == (i == tool));
            CHECK(backend.can_unload_from_toolhead(i) == (i == tool));
            CHECK(backend.get_slot_info(i).status ==
                  (i == tool ? helix::SlotStatus::LOADED : helix::SlotStatus::AVAILABLE));
        }
    };

    // Tool objects with no carriage frame behind them.
    backend.feed(ToolChangerLoadHelper::every_tool_mounted(4));
    CHECK_FALSE(backend.is_filament_loaded());
    check_loaded(-1);

    // Both in one frame, the mock's shape.
    json status = ToolChangerLoadHelper::every_tool_mounted(4);
    status["toolchanger"] = json{{"status", "ready"}, {"tool_number", 1}};
    backend.feed(status);
    check_loaded(1);

    // A later tool-only delta demotes nothing.
    backend.feed(ToolChangerLoadHelper::every_tool_mounted(4, /*mounted=*/false));
    check_loaded(1);
}
