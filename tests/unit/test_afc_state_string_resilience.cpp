// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// AFC state and console strings are matched after normalizing case and
// separators, and a state never seen before is shown as words.

#include "ams_backend_afc.h"
#include "ams_types.h"
#include "test_helpers/afc_test_access.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace helix {

class AfcStateStringHelper : public AmsBackendAfc {
  public:
    AfcStateStringHelper() : AmsBackendAfc(nullptr, nullptr) {}

    void initialize_test_lanes(int count) {
        std::vector<std::string> names;
        for (int i = 0; i < count; ++i) {
            names.push_back("lane" + std::to_string(i + 1));
        }
        AfcTestAccess::initialize_slots(*this, names);
    }

    void feed_afc_state(const nlohmann::json& afc_data) {
        nlohmann::json notification;
        nlohmann::json params;
        params["AFC"] = afc_data;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    const AmsSystemInfo& info() const {
        return system_info_;
    }

    using AmsBackendAfc::match_narration_phase;
};
} // namespace helix

// ams_action_from_string()

TEST_CASE("AFC state words map to actions, however they are spelled", "[afc][state][resilience]") {
    struct Row {
        const char* state;
        AmsAction action;
        bool recognized;
    };
    // recognized == true means an exact match after normalizing case, spaces and
    // separators, not a rescue by the substring fallback.
    const Row rows[] = {
        {"ToolSwap", AmsAction::SELECTING, true},
        {"ToolDock", AmsAction::SELECTING, true},
        {"ToolPickup", AmsAction::SELECTING, true},
        {"Tool swap", AmsAction::SELECTING, true}, // AFC before 1.2.0
        {"TOOL_SWAP", AmsAction::SELECTING, true},
        {"tool-swap", AmsAction::SELECTING, true},
        {"toolSwap", AmsAction::SELECTING, true},
        {"Tool  Swap", AmsAction::SELECTING, true},
        {"tool.swap", AmsAction::SELECTING, true},
        {"  ToolSwap  ", AmsAction::SELECTING, true},
        {"Ejecting", AmsAction::UNLOADING, true},
        {"Moving", AmsAction::SELECTING, true},
        {"Restoring", AmsAction::SELECTING, true},
        {"Initialized", AmsAction::IDLE, true},
        {"Idle", AmsAction::IDLE, true},
        {"Loading", AmsAction::LOADING, true},
        {"Unloading", AmsAction::UNLOADING, true},
        {"Selecting", AmsAction::SELECTING, true},
        {"Homing", AmsAction::RESETTING, true},
        {"Resetting", AmsAction::RESETTING, true},
        {"Forming Tip", AmsAction::FORMING_TIP, true},
        {"Cutting", AmsAction::CUTTING, true},
        {"Cutting Tip", AmsAction::CUTTING, true},
        {"Cutting Filament", AmsAction::CUTTING, true},
        {"Loading Ext", AmsAction::LOADING, true},
        {"Exiting Ext", AmsAction::UNLOADING, true},
        {"Heating", AmsAction::HEATING, true},
        {"Checking", AmsAction::CHECKING, true},
        {"Purging", AmsAction::PURGING, true},
        {"Paused", AmsAction::PAUSED, true},
        {"Error", AmsAction::ERROR, true},
        {"", AmsAction::IDLE, true}, // no state is not drift
        {"Blorptastic", AmsAction::IDLE, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.state);
        bool recognized = !row.recognized;
        CHECK(ams_action_from_string(row.state, &recognized) == row.action);
        CHECK(recognized == row.recognized);
    }
    // "unloading" contains "loading": the fallback must test for unload first.
    CHECK(ams_action_from_string("Tool Unloading") == AmsAction::UNLOADING);
    CHECK(ams_action_from_string("ToolUnload") == AmsAction::UNLOADING);
    CHECK(ams_action_from_string("Lane Unloading") == AmsAction::UNLOADING);
    CHECK(ams_action_from_string("Tool Loading") == AmsAction::LOADING);
    CHECK(ams_action_from_string("HUB Loading") == AmsAction::LOADING);
}

// operation_detail reaches the UI verbatim, so a raw wire token must not.

TEST_CASE("AFC state is shown as words, not as the wire token", "[afc][state][resilience]") {
    struct Row {
        const char* state;
        const char* shown;
        AmsAction action;
    };
    const Row rows[] = {
        {"ToolSwap", "Tool swap", AmsAction::SELECTING},
        {"SomeFutureState", "Some future state", AmsAction::IDLE},
        {"SOME_LOUD_STATE", "Some loud state", AmsAction::IDLE},
        {"purging_bucket", "Purging bucket", AmsAction::PURGING},
        {"Loading", "Loading", AmsAction::LOADING},
        {"Unloading", "Unloading", AmsAction::UNLOADING},
    };
    for (const Row& row : rows) {
        CAPTURE(row.state);
        AfcStateStringHelper afc;
        afc.initialize_test_lanes(4);
        afc.feed_afc_state({{"current_state", row.state}});
        CHECK(afc.info().operation_detail == row.shown);
        CHECK(afc.info().action == row.action);
    }
}

// Console narration to step-bar phase

TEST_CASE("AFC console lines map to a narration phase", "[afc][narration][resilience]") {
    struct Row {
        const char* line;
        const char* phase; ///< nullptr: no phase
    };
    const Row rows[] = {
        {"AFC_Brush: Clean Nozzle", "brush"}, // config/macros/Brush.cfg
        {"AFC Brush - Clean nozzle", "brush"},
        {"afc_brush:clean", "brush"},
        {"[AFC_Brush] Clean Nozzle!", "brush"},
        {"AFC_Brush: Move to Brush.", "brush"},
        {"lane1 is now loaded in toolhead", "load"}, // beats a generic "loading"
        {"Loading lane: lane2", "feed"},
        {"Moving to hub", "feed"},
        {"Unloading lane1", "unload"}, // contains "loading lane"
        {"AFC_Poop: Starting poop", "poop"},
        {"Purging filament", "poop"},
        {"AFC_Kick: Starting Filament Kick", "kick"},
        {"AFC_Cut: Cut Filament", "cut"},
        {"Klipper state: ready", nullptr},
        {"", nullptr},
    };
    AfcStateStringHelper afc;
    for (const Row& row : rows) {
        CAPTURE(row.line);
        const auto phase = afc.match_narration_phase(row.line);
        REQUIRE(phase.has_value() == (row.phase != nullptr));
        if (row.phase) {
            CHECK(*phase == row.phase);
        }
    }
}
