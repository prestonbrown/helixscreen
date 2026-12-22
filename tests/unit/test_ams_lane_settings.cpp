// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The rules behind a lane's Endless Spool backup dropdown: when the row shows,
// what it offers, and what a pick is refused for (helix::ui::lane_settings).

#include "ui_ams_lane_settings.h"

#include "ams_types.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;
using namespace helix::ui;

// A read-only backend's row shows only on a slot that has a backup: anywhere
// else it reads a permanent "None" that looks like "nothing configured" (#1464).
TEST_CASE("lane_settings::show_backup_row needs a relation, not just availability",
          "[ams][lane_settings][endless_spool]") {
    // Slot 0 backs onto slot 1; nothing else has an edge.
    const EndlessSpoolConfig none;
    const EndlessSpoolConfig edge = endless_spool_config_from_edges({1, -1, -1, -1});

    const EndlessSpoolCapabilities unsupported;
    const EndlessSpoolCapabilities plugin_missing{
        .availability = EndlessSpoolAvailability::RequiresPlugin,
        .enabled = EndlessSpoolEnabled::Off,
        .editability = EndlessSpoolEditability::ReadOnly,
        .restriction = EndlessSpoolRestriction::PluginMissing};
    const EndlessSpoolCapabilities editable{.availability = EndlessSpoolAvailability::Available,
                                            .enabled = EndlessSpoolEnabled::On,
                                            .editability = EndlessSpoolEditability::PerSlot};
    const EndlessSpoolCapabilities read_only{.availability = EndlessSpoolAvailability::Available,
                                             .enabled = EndlessSpoolEnabled::On,
                                             .editability = EndlessSpoolEditability::ReadOnly,
                                             .restriction =
                                                 EndlessSpoolRestriction::FirmwareManaged};

    struct Row {
        const char* name;
        const EndlessSpoolCapabilities& caps;
        const EndlessSpoolConfig& config;
        int slot;
        bool shown;
    };
    const Row rows[] = {
        {"unsupported", unsupported, edge, 0, false},
        {"plugin missing", plugin_missing, edge, 0, false},
        {"editable, nothing set", editable, none, 0, true},
        {"read-only, no edges", read_only, none, 0, false},
        {"read-only, the slot with the edge", read_only, edge, 0, true},
        {"read-only, another slot", read_only, edge, 1, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(lane_settings::show_backup_row(row.caps, row.config, row.slot) == row.shown);
    }
}

TEST_CASE("Backup options are tagged by the backend's eligibility rule",
          "[ams][lane_settings][endless_spool][1250]") {
    bool asked = false;
    const auto eligible = [&asked](int, int candidate) {
        asked = true;
        if (candidate == 2)
            return BackupEligibility::GradeDiffers;
        return candidate == 3 ? BackupEligibility::Incompatible : BackupEligibility::Eligible;
    };

    // Bays 4-7 belong to a box that is not there.
    const auto candidates = lane_settings::backup_candidates({0, 1, 2, 3, 8, 9}, 0);
    REQUIRE(candidates == std::vector<int>{1, 2, 3, 8, 9});
    const std::string options =
        lane_settings::backup_options(LaneNoun::Lane, candidates, 0, eligible);

    std::vector<std::string> lines;
    for (size_t start = 0; start <= options.size();) {
        const size_t end = options.find('\n', start);
        lines.push_back(options.substr(start, end - start));
        start = end == std::string::npos ? options.size() + 1 : end + 1;
    }
    REQUIRE(lines.size() == 6);
    CHECK(lines[0] == "None");
    // In the backend's noun, numbered from 1.
    const char* const names[] = {"Lane 2", "Lane 3", "Lane 4", "Lane 9", "Lane 10"};
    const char* const tags[] = {"", "(different grade)", "(incompatible)", "", ""};
    for (size_t i = 0; i < 5; ++i) {
        CAPTURE(names[i]);
        const std::string& line = lines[i + 1];
        CHECK(line.find(names[i]) != std::string::npos);
        CHECK((line.find("(different grade)") != std::string::npos) ==
              (std::string(tags[i]) == "(different grade)"));
        CHECK((line.find("(incompatible)") != std::string::npos) ==
              (std::string(tags[i]) == "(incompatible)"));
    }

    // With no open slot the rule is not asked.
    asked = false;
    lane_settings::backup_options(LaneNoun::Lane, candidates, -1, eligible);
    CHECK_FALSE(asked);
}

TEST_CASE("The change handler refuses only an incompatible pick",
          "[ams][lane_settings][endless_spool][1250]") {
    struct Row {
        const char* name;
        int slot;
        int backup;
        BackupEligibility verdict;
        bool refused;
    };
    const Row rows[] = {
        {"clearing a backup", 0, -1, BackupEligibility::Incompatible, false},
        {"incompatible", 0, 2, BackupEligibility::Incompatible, true},
        {"eligible", 0, 2, BackupEligibility::Eligible, false},
        // The user is told, then allowed: a refusal would end a print at runout.
        {"different grade", 0, 2, BackupEligibility::GradeDiffers, false},
        {"no open slot", -1, 2, BackupEligibility::Incompatible, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(lane_settings::backup_refused(
                  row.slot, row.backup, [&row](int, int) { return row.verdict; }) == row.refused);
    }
}
