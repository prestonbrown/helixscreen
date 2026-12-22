// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_icon_codepoints.h"

#include "afc_defaults.h"
#include "ams_backend_ace.h"
#include "ams_backend_cfs.h"
#include "ams_device_sections.h"
#include "ams_types.h"
#include "hh_defaults.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::printer;

TEST_CASE("default device actions: which move the machine and which run while paused",
          "[ams][device_actions]") {
    struct Row {
        const char* name;
        std::vector<DeviceAction> actions;
        std::set<std::string> moving;
        std::set<std::string> while_paused;
    };
    const Row rows[] = {
        {"AFC",
         afc_default_actions(),
         {"calibration_wizard", "test_lanes", "change_blade", "park", "brush"},
         {}},
        {"Happy Hare",
         hh_default_actions(),
         {"calibrate_bowden", "calibrate_encoder", "calibrate_gear", "calibrate_gates",
          "load_extruder", "unload_extruder", "test_load", "test_move"},
         {"load_extruder", "unload_extruder"}},
        {"ACE",
         helix::AmsBackendAce(nullptr, nullptr).get_device_actions(),
         {"ace_manual_feed", "ace_manual_retract"},
         {}},
        {"CFS", AmsBackendCfs(nullptr, nullptr).get_device_actions(), {"nozzle_clean"}, {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        std::set<std::string> moving;
        std::set<std::string> while_paused;
        for (const auto& a : row.actions) {
            if (a.moves_machine) {
                moving.insert(a.id);
            }
            if (a.allowed_while_paused) {
                while_paused.insert(a.id);
            }
        }
        CHECK(moving == row.moving);
        CHECK(while_paused == row.while_paused);
    }
}

TEST_CASE("every backend's default sections and actions are well-formed",
          "[ams][device_actions][device_sections][icons]") {
    for (const auto& kind : helix::printer::kDeviceSectionKinds) {
        INFO(kind.id);
        CHECK(helix::ui::icon::lookup_codepoint(kind.icon) != nullptr);
    }

    const helix::AmsBackendAce ace(nullptr, nullptr);
    const AmsBackendCfs cfs(nullptr, nullptr);
    struct Row {
        const char* name;
        std::vector<DeviceSection> sections;
        std::vector<DeviceAction> actions;
    };
    const Row rows[] = {
        {"AFC", afc_default_sections(), afc_default_actions()},
        {"Happy Hare", hh_default_sections(), hh_default_actions()},
        {"ACE", ace.get_device_sections(), ace.get_device_actions()},
        {"CFS", cfs.get_device_sections(), cfs.get_device_actions()},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        REQUIRE_FALSE(row.sections.empty());
        REQUIRE_FALSE(row.actions.empty());
        std::set<std::string> section_ids;
        int last_order = -1;
        for (const auto& section : row.sections) {
            INFO("section " << section.id);
            const auto* kind = helix::printer::find_device_section_kind(section.id);
            REQUIRE(kind != nullptr);
            CHECK(section.label == kind->label);
            CHECK(section.icon == kind->icon);
            CHECK_FALSE(section.description.empty());
            CHECK(section.display_order > last_order);
            last_order = section.display_order;
            CHECK(section_ids.insert(section.id).second);
        }
        std::set<std::string> action_ids;
        for (const auto& a : row.actions) {
            INFO("action " << a.id << " icon " << a.icon);
            CHECK_FALSE(a.id.empty());
            CHECK_FALSE(a.label.empty());
            CHECK(section_ids.count(a.section) == 1);
            CHECK(action_ids.insert(a.id).second);
            if (!a.icon.empty()) {
                CHECK(helix::ui::icon::lookup_codepoint(a.icon.c_str()) != nullptr);
            }
            if (a.type == ActionType::SLIDER) {
                CHECK(a.min_value < a.max_value);
                CHECK_FALSE(a.unit.empty());
            }
            if (a.type == ActionType::DROPDOWN) {
                CHECK(a.options.size() >= 2);
            }
        }
    }
}
