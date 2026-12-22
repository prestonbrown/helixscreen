// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_toolhead_extruder_identity.cpp
 * @brief Toolhead badges name the extruder, not an AFC lane alias (#1229 defect 2).
 *
 * AFC's per-lane `map` alias (T0, T1, ...) is a different number from the
 * extruder a lane feeds: the lane feeding `extruder5` can be mapped `T0`. `T`
 * means the lane alias and only that; toolhead nodes carry extruder identity,
 * `E<n>`, taken from the extruder NAME.
 *
 * Physical node order is not ascending by extruder — it follows the unit order
 * and, inside a PARALLEL unit, alphabetical extruder names:
 *
 *   HTLF_1  (mixed,    first_physical=0) -> extruder, extruder1, extruder2
 *   Tools   (parallel, first_physical=3) -> extruder4, extruder5
 *   AMS_1   (hub,      first_physical=5) -> extruder3
 */

#include "ams_backend_afc.h"
#include "ams_types.h"
#include "display_numbering.h"
#include "ui/ams_drawing_utils.h"

#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

std::string fixture_dir() {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    if (pos != std::string::npos) {
        return src.substr(0, pos) + "/tests/fixtures/";
    }
    return "tests/fixtures/";
}

nlohmann::json load_fixture(const std::string& name) {
    const std::string path = fixture_dir() + name;
    std::ifstream f(path);
    INFO("fixture missing or unreadable: " << path);
    REQUIRE(f.is_open());
    nlohmann::json j;
    f >> j;
    return j;
}

/// Discovers lanes from the capture's object list and feeds its status frames.
class AfcLayoutHelper : public AmsBackendAfc {
  public:
    AfcLayoutHelper() : AmsBackendAfc(nullptr, nullptr) {}

    void discover(const nlohmann::json& object_list) {
        std::vector<std::string> lanes;
        std::vector<std::string> hubs;
        for (const auto& entry : object_list) {
            const std::string name = entry.get<std::string>();
            if (name.rfind("AFC_lane ", 0) == 0) {
                lanes.push_back(name.substr(9));
            } else if (name.rfind("AFC_hub ", 0) == 0) {
                hubs.push_back(name.substr(8));
            }
        }
        set_discovered_lanes(lanes, hubs);
    }

    void feed(const nlohmann::json& params_inner) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params_inner, 0.0});
        handle_status_update(notification);
    }

    /// The first frame creates the slots, so per-lane data parsed during it
    /// lands before they exist. Feed until it has settled.
    void feed_until_settled(const nlohmann::json& params, int frames = 3) {
        for (int i = 0; i < frames; ++i) {
            feed(params);
        }
    }
};

/// Global slot index of the (single) lane feeding @p extruder, or -1.
int global_slot_for_extruder(const AmsSystemInfo& info, const std::string& extruder) {
    for (const auto& unit : info.units) {
        for (size_t s = 0; s < unit.slots.size(); ++s) {
            if (unit.slots[s].extruder_name == extruder) {
                return unit.first_slot_global_index + static_cast<int>(s);
            }
        }
    }
    return -1;
}

/// Lanes whose extruder name actually landed. Zero here means the per-lane data
/// was parsed before the slots existed and every assertion below is vacuous.
int lanes_with_extruder_names(const AmsSystemInfo& info) {
    int n = 0;
    for (const auto& unit : info.units) {
        for (const auto& slot : unit.slots) {
            if (!slot.extruder_name.empty()) {
                ++n;
            }
        }
    }
    return n;
}

} // namespace

TEST_CASE("extruder name -> tool number is the only naming rule",
          "[ams][afc][1229][toolchanger][badges]") {
    CHECK(helix::tool_number_for_extruder("extruder") == 0);
    CHECK(helix::tool_number_for_extruder("extruder5") == 5);
    CHECK(helix::tool_number_for_extruder("extruder10") == 10);

    // Not extruders, and emphatically not tool 0 — the catch-all that let a
    // missing name masquerade as "E0".
    CHECK_FALSE(helix::tool_number_for_extruder("").has_value());
    CHECK_FALSE(helix::tool_number_for_extruder("foo").has_value());
    CHECK_FALSE(helix::tool_number_for_extruder("extruderX").has_value());
}

TEST_CASE("AFC toolchanger: toolhead nodes carry extruder identity, not lane aliases",
          "[ams][afc][1229][toolchanger][badges]") {
    auto fixture = load_fixture("afc_toolchanger_multiunit.json");

    AfcLayoutHelper afc;
    afc.discover(fixture["object_list"]);
    afc.feed_until_settled(fixture["status"]);

    const AmsSystemInfo info = afc.get_system_info();

    // Without the names on the slots the assertions below pass against nothing. The capture
    // declares an extruder on each of its ten lanes.
    REQUIRE(lanes_with_extruder_names(info) == 10);

    const auto layout = ams_draw::compute_system_tool_layout(info, &afc);

    const std::vector<std::string> expected = {"extruder",  "extruder1", "extruder2",
                                               "extruder4", "extruder5", "extruder3"};
    CHECK(layout.physical_to_extruder_name == expected);
    CHECK(ams_draw::layout_has_extruder_identity(layout));

    const auto badges = ams_draw::compute_tool_badge_labels(layout, info, -1, -1);
    REQUIRE(badges.labels.size() == expected.size());
    for (size_t p = 0; p < expected.size(); ++p) {
        INFO("physical node " << p << " is " << expected[p]);
        CHECK(badges.labels[p] == helix::ui::active_extruder_head_badge_label(expected[p]));
    }
}

namespace {

/// The badges a layout without extruder identity gets: each nozzle as the head
/// its tool prints through, a nozzle on a hub shared across units by position.
std::vector<std::string> legacy_head_badges(const ams_draw::SystemToolLayout& layout) {
    std::vector<int> tools = layout.physical_to_virtual_label;
    if (layout.total_physical_tools > 1) {
        for (const auto& group : layout.hub_groups) {
            if (!group.hub_id.empty() && group.physical_tool >= 0 &&
                group.physical_tool < static_cast<int>(tools.size()))
                tools[static_cast<size_t>(group.physical_tool)] = group.physical_tool;
        }
    }
    std::vector<std::string> out;
    for (const int tool : tools)
        out.push_back(helix::ui::active_toolhead_badge_label_for_tool(tool));
    return out;
}

} // namespace

TEST_CASE("AFC toolchanger: an active lane's alias is never written onto a toolhead",
          "[ams][afc][1229][toolchanger][badges]") {
    auto fixture = load_fixture("afc_toolchanger_multiunit.json");

    AfcLayoutHelper afc;
    afc.discover(fixture["object_list"]);
    afc.feed_until_settled(fixture["status"]);

    const AmsSystemInfo info = afc.get_system_info();
    REQUIRE(lanes_with_extruder_names(info) > 0);

    const auto layout = ams_draw::compute_system_tool_layout(info, &afc);
    REQUIRE(ams_draw::layout_has_extruder_identity(layout));

    // Make the extruder5 lane the active one. Its alias (T0) disagrees with its
    // extruder identity (E5), so the legacy "stamp the active slot's mapped_tool
    // onto the active node" step would visibly corrupt the badge.
    const int active_slot = global_slot_for_extruder(info, "extruder5");
    REQUIRE(active_slot >= 0);
    const SlotInfo* slot = info.get_slot_global(active_slot);
    REQUIRE(slot != nullptr);
    REQUIRE(slot->mapped_tool == 0);

    const int active_node = 4; // extruder5's physical node
    REQUIRE(layout.physical_to_extruder_name[active_node] == "extruder5");

    const auto badges = ams_draw::compute_tool_badge_labels(layout, info, active_slot, active_node);
    INFO("active lane alias T" << slot->mapped_tool << " must not overwrite the E5 badge");
    CHECK(badges.labels[active_node] == helix::ui::active_extruder_head_badge_label("extruder5"));

    // Without extruder names a toolhead of several is still badged as a head:
    // the active lane's alias is a lane's number, so it never lands on a head.
    ams_draw::SystemToolLayout legacy = layout;
    legacy.physical_to_extruder_name.assign(legacy.physical_to_extruder_name.size(), std::string());
    const auto legacy_badges =
        ams_draw::compute_tool_badge_labels(legacy, info, active_slot, active_node);
    CHECK(legacy_badges.labels == legacy_head_badges(legacy));
}

TEST_CASE("AFC toolchanger: partial extruder identity falls back to T labels",
          "[ams][afc][1229][toolchanger][badges]") {
    auto fixture = load_fixture("afc_toolchanger_multiunit.json");

    AfcLayoutHelper afc;
    afc.discover(fixture["object_list"]);
    afc.feed_until_settled(fixture["status"]);

    const AmsSystemInfo info = afc.get_system_info();
    REQUIRE(lanes_with_extruder_names(info) > 0);

    const auto layout = ams_draw::compute_system_tool_layout(info, &afc);
    REQUIRE(ams_draw::layout_has_extruder_identity(layout));

    // Every broken name list, each node of it unknown in turn included.
    std::vector<std::vector<std::string>> broken;
    const auto& names = layout.physical_to_extruder_name;
    for (size_t blanked = 0; blanked < names.size(); ++blanked) {
        broken.push_back(names);
        broken.back()[blanked].clear();
    }
    broken.push_back(names);
    broken.back()[0] = "extruderX"; // unparseable
    broken.push_back(names);
    broken.back().pop_back(); // short

    for (size_t i = 0; i < broken.size(); ++i) {
        INFO("broken list " << i);
        ams_draw::SystemToolLayout partial = layout;
        partial.physical_to_extruder_name = broken[i];
        CHECK_FALSE(ams_draw::layout_has_extruder_identity(partial));
        CHECK(ams_draw::compute_tool_badge_labels(partial, info, -1, -1).labels ==
              legacy_head_badges(partial));
    }

    const ams_draw::SystemToolLayout empty;
    CHECK_FALSE(ams_draw::layout_has_extruder_identity(empty));
    CHECK(ams_draw::compute_tool_badge_labels(empty, info, -1, -1).labels.empty());
}
