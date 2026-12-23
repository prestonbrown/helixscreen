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
