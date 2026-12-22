// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_device_actions_config.cpp
 * @brief Unit tests for AFC config-backed device actions
 *
 * Tests for AFC configuration file integration with device actions:
 * - Hub & Cutter settings (from AFC.cfg)
 * - Purge & Wipe settings (from AFC.cfg [AFC] poop/wipe + [AFC_poop] purge_length)
 * - Purge/wipe toggles via G-code (AFC_TOGGLE_MACRO)
 * - Tip method from AFC.cfg
 */

#include "../lvgl_test_fixture.h"
#include "afc_config_manager.h"
#include "ams_backend_afc.h"
#include "ams_types.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "test_helpers/afc_test_access.h"

#include <algorithm>
#include <any>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;

// Sample AFC.cfg content for tests — includes [AFC] poop/wipe and [AFC_poop] purge_length
static const char* kSampleAfcCfg = R"(
[AFC]
tool_start: direct
poop: True
wipe: False

[AFC_poop]
purge_length: 100

[AFC_hub Turtle_1]
cut: True
cut_dist: 42.5
afc_bowden_length: 450
assisted_retract: False
)";

namespace helix {

/**
 * @brief Test helper to access AmsBackendAfc private config members
 */
class AmsBackendAfcConfigHelper {
  public:
    static void set_configs_loaded(AmsBackendAfc& backend, bool loaded) {
        AfcTestAccess::configs_loaded(backend) = loaded;
    }

    static AfcConfigManager* get_afc_config(AmsBackendAfc& backend) {
        return AfcTestAccess::afc_config(backend).get();
    }

    static void create_configs(AmsBackendAfc& backend) {
        AfcTestAccess::afc_config(backend) = std::make_unique<AfcConfigManager>(nullptr);
    }

    static void load_test_configs(AmsBackendAfc& backend) {
        create_configs(backend);
        AfcTestAccess::afc_config(backend)->load_from_string(kSampleAfcCfg, "AFC/AFC.cfg");
        AfcTestAccess::configs_loaded(backend) = true;
    }

    static void set_tip_method(AmsBackendAfc& backend, TipMethod method) {
        AfcTestAccess::system_info(backend).tip_method = method;
    }
};
} // namespace helix

namespace {
/// Records what the backend would send to the printer.
class GcodeCapture : public AmsBackendAfc {
  public:
    GcodeCapture() : AmsBackendAfc(nullptr, nullptr) {}
    AmsError execute_gcode(const std::string& gcode) override {
        sent.push_back(gcode);
        return AmsErrorHelper::success();
    }
    std::vector<std::string> sent;
};
} // namespace

// Helper to find action by ID
static const DeviceAction* find_action(const std::vector<DeviceAction>& actions,
                                       const std::string& id) {
    auto it = std::find_if(actions.begin(), actions.end(),
                           [&id](const DeviceAction& a) { return a.id == id; });
    return it != actions.end() ? &(*it) : nullptr;
}

// Each setting reads its own key: poop and wipe from [AFC], purge_length from
// [AFC_poop], the rest from the hub section.
TEST_CASE("AFC config settings show what the config holds", "[ams][afc][device_actions][config]") {
    const char* custom_cfg = R"(
[AFC]
poop: False
wipe: True

[AFC_poop]
purge_length: 120

[AFC_hub MyHub]
cut: False
cut_dist: 75.0
afc_bowden_length: 600
assisted_retract: True
)";
    struct Row {
        const char* id;
        const char* section;
        ActionType type;
        float sample, custom; ///< a toggle's bool as 0 or 1
    };
    const Row rows[] = {
        {"hub_cut_enabled", "hub", ActionType::TOGGLE, 1, 0},
        {"hub_cut_dist", "hub", ActionType::SLIDER, 42.5f, 75},
        {"hub_bowden_length", "hub", ActionType::SLIDER, 450, 600},
        {"assisted_retract", "hub", ActionType::TOGGLE, 0, 1},
        {"purge_enabled", "purge", ActionType::TOGGLE, 1, 0},
        {"purge_length", "purge", ActionType::SLIDER, 100, 120},
        {"brush_enabled", "purge", ActionType::TOGGLE, 0, 1},
    };
    for (const bool custom : {false, true}) {
        AmsBackendAfc backend(nullptr, nullptr);
        AmsBackendAfcConfigHelper::create_configs(backend);
        AmsBackendAfcConfigHelper::get_afc_config(backend)->load_from_string(
            custom ? custom_cfg : kSampleAfcCfg, "AFC/AFC.cfg");
        AmsBackendAfcConfigHelper::set_configs_loaded(backend, true);
        const auto actions = backend.get_device_actions();
        for (const Row& row : rows) {
            CAPTURE(custom, row.id);
            const auto* action = find_action(actions, row.id);
            REQUIRE(action != nullptr);
            CHECK(action->section == row.section);
            CHECK(action->type == row.type);
            CHECK(action->enabled);
            REQUIRE(action->current_value.has_value());
            const float want = custom ? row.custom : row.sample;
            if (row.type == ActionType::TOGGLE) {
                CHECK(std::any_cast<bool>(action->current_value) == (want != 0));
            } else {
                CHECK(std::any_cast<float>(action->current_value) == Catch::Approx(want));
            }
        }
    }
}

TEST_CASE("AFC config settings are disabled and refused until the config is read",
          "[ams][afc][device_actions][config]") {
    AmsBackendAfc backend(nullptr, nullptr);
    const auto actions = backend.get_device_actions();
    for (const char* id : {"hub_cut_enabled", "hub_cut_dist", "hub_bowden_length",
                           "assisted_retract", "purge_enabled", "purge_length", "brush_enabled"}) {
        CAPTURE(id);
        const auto* action = find_action(actions, id);
        REQUIRE(action != nullptr);
        CHECK_FALSE(action->enabled);
        CHECK(action->disable_reason == "Loading configuration...");
        CHECK_FALSE(backend.execute_device_action(id, std::any(true)).success());
    }
}

namespace {

/// A backend whose AFC.cfg was fetched from a mock printer.
struct ConfigFetchFixture : LVGLTestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    AmsBackendAfc backend{nullptr, nullptr};

    ConfigFetchFixture() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        // A config root holding other files: AFC's own answer 404.
        api->transfers_mock().set_config_files({{"printer.cfg", "[printer]\n"}});
    }

    std::vector<DeviceAction> fetch() {
        AfcTestAccess::afc_config(backend) = std::make_unique<AfcConfigManager>(api.get());
        AfcTestAccess::afc_config(backend)->load("AFC/AFC.cfg", nullptr);
        AmsBackendAfcConfigHelper::set_configs_loaded(backend, true);
        return backend.get_device_actions();
    }

    [[nodiscard]] size_t downloads_of(const std::string& path) const {
        const auto& all = api->transfers_mock().config_downloads();
        return static_cast<size_t>(std::count(all.begin(), all.end(), path));
    }
};

constexpr const char* kConfigBackedIds[] = {
    "hub_cut_enabled", "hub_cut_dist", "hub_bowden_length", "assisted_retract",
    "purge_enabled",   "purge_length", "brush_enabled"};

} // namespace

TEST_CASE_METHOD(ConfigFetchFixture, "A printer with no AFC.cfg drops the settings it would hold",
                 "[ams][afc][device_actions][config]") {
    // COSMOS keeps AFC's config read-only beside Klipper's: the fetch finds no file.
    const auto actions = fetch();

    CHECK(downloads_of("AFC/AFC.cfg") == 1);
    size_t present = 0;
    for (const char* id : kConfigBackedIds) {
        present += find_action(actions, id) != nullptr ? 1 : 0;
    }
    CHECK(present == 0);
    // Actions that need no config file stay.
    CHECK(find_action(actions, "calibration_wizard") != nullptr);
}

TEST_CASE_METHOD(ConfigFetchFixture,
                 "A failed AFC.cfg fetch is retried once, then its settings say so",
                 "[ams][afc][device_actions][config]") {
    api->transfers_mock().set_config_file_error("AFC/AFC.cfg",
                                                MoonrakerError::timeout("download_file", 5000));
    const auto actions = fetch();

    CHECK(downloads_of("AFC/AFC.cfg") == 2);
    const auto* purge = find_action(actions, "purge_length");
    REQUIRE(purge != nullptr);
    CHECK_FALSE(purge->enabled);
    CHECK(purge->disable_reason == "Could not read the AFC config");
}

TEST_CASE("Purge and brush toggles send their AFC_TOGGLE_MACRO command",
          "[ams][afc][device_actions][config]") {
    GcodeCapture backend;
    AmsBackendAfcConfigHelper::load_test_configs(backend);

    CHECK(backend.execute_device_action("purge_enabled", std::any(false)).success());
    CHECK(backend.execute_device_action("brush_enabled", std::any(true)).success());
    CHECK(backend.sent ==
          std::vector<std::string>{"AFC_TOGGLE_MACRO POOP=0", "AFC_TOGGLE_MACRO WIPE=1"});
}

TEST_CASE("AFC tip method follows AFC.cfg, and is none when it does not load",
          "[ams][afc][device_actions][config][tip_method]") {
    AmsBackendAfc backend(nullptr, nullptr);
    CHECK(backend.get_system_info().tip_method == TipMethod::NONE); // before AFC.cfg

    struct Case {
        const char* name;
        const char* cfg;
        TipMethod want;
    };
    const Case cases[] = {
        {"tool_cut", "[AFC]\ntool_cut: True\nform_tip: False\n", TipMethod::CUT},
        {"hub cut", "[AFC]\ntool_cut: False\n[AFC_hub Turtle_1]\ncut: True\n", TipMethod::CUT},
        {"form_tip", "[AFC]\ntool_cut: False\nform_tip: True\n", TipMethod::TIP_FORM},
        {"cut wins over form_tip", "[AFC]\ntool_cut: True\nform_tip: True\n", TipMethod::CUT},
        {"both off", "[AFC]\ntool_cut: False\nform_tip: False\n", TipMethod::NONE},
    };
    for (const Case& c : cases) {
        AmsBackendAfcConfigHelper::set_tip_method(backend, TipMethod::CUT);
        AmsBackendAfcConfigHelper::create_configs(backend);
        AfcTestAccess::afc_config(backend)->load_from_string(c.cfg, "AFC/AFC.cfg");
        AfcTestAccess::update_tip_method_from_config(backend);
        CAPTURE(c.name);
        CHECK(backend.get_system_info().tip_method == c.want);
    }

    // A failed load: the method is unknown again.
    AmsBackendAfcConfigHelper::set_tip_method(backend, TipMethod::CUT);
    AmsBackendAfcConfigHelper::create_configs(backend);
    AfcTestAccess::update_tip_method_from_config(backend);
    CHECK(backend.get_system_info().tip_method == TipMethod::NONE);
}
