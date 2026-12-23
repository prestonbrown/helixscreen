// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Which pressure advance K a lane gets: the activation decision and the job's table.
#include "lane_pressure_advance.h"

#include "../catch_amalgamated.hpp"

using namespace helix::lane_pa;

TEST_CASE("an activation picks the lane's K, then the filament's", "[pa][lane_pa]") {
    using Mm = std::optional<double>;
    using K = std::optional<float>;
    constexpr auto kNone = std::nullopt;
    struct Row {
        const char* name;
        K lane;
        Mm tuned_on;
        K filament;
        Mm nozzle;
        K want;
        Source source; // unused when nothing applies
    };
    const Row rows[] = {
        {"lane beats filament", 0.032f, kNone, 0.028f, kNone, 0.032f, Source::Lane},
        {"no lane K", kNone, kNone, 0.028f, kNone, 0.028f, Source::Filament},
        {"other nozzle", 0.032f, 0.4, 0.028f, 0.6, 0.028f, Source::Filament},
        {"same nozzle", 0.032f, 0.4, 0.028f, 0.4, 0.032f, Source::Lane},
        {"same to two decimals", 0.032f, 0.4, 0.028f, 0.4000001, 0.032f, Source::Lane},
        {"0.42 is not 0.4", 0.032f, 0.4, 0.028f, 0.42, 0.028f, Source::Filament},
        {"tuned nozzle unknown", 0.032f, kNone, kNone, 0.6, 0.032f, Source::Lane},
        {"fitted nozzle unknown", 0.032f, 0.4, kNone, kNone, 0.032f, Source::Lane},
        {"zero is a K", 0.0f, kNone, 0.028f, kNone, 0.0f, Source::Lane},
        {"the largest K", kMaxK, kNone, 0.028f, kNone, kMaxK, Source::Lane},
        {"too large", kMaxK + 0.01f, kNone, 0.028f, kNone, 0.028f, Source::Filament},
        {"negative", -0.001f, kNone, 0.028f, kNone, 0.028f, Source::Filament},
        {"invalid with no filament K", 5.0f, kNone, kNone, kNone, kNone, Source::Lane},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        Inputs in;
        if (r.lane)
            in.lane = LaneK{*r.lane, r.tuned_on};
        in.filament_k = r.filament;
        in.nozzle_mm = r.nozzle;
        const Decision d = decide_activation(in);
        CHECK(d.k == r.want);
        CHECK(d.skip == (r.want ? Skip::None : Skip::NothingSaved));
        if (r.want)
            CHECK(d.source == r.source);
    }
}

TEST_CASE("a lane's K note says where it came from, else what applies instead", "[pa][lane_pa]") {
    using helix::lane_pa::lane_k_note;
    CHECK(lane_k_note(0.04f, "calibration", 0.4, std::nullopt) == "From calibration, 0.4 mm");
    CHECK(lane_k_note(0.04f, "calibration", std::nullopt, std::nullopt) == "From calibration");
    CHECK(lane_k_note(0.04f, "user", 0.4, std::nullopt) == "Set by hand");
    // The lane's own K wins over the filament's.
    CHECK(lane_k_note(0.04f, "user", 0.4, 0.028f) == "Set by hand");
    CHECK(lane_k_note(std::nullopt, "", std::nullopt, 0.028f) ==
          "Spoolman filament: 0.0280 applies");
    CHECK(lane_k_note(std::nullopt, "", std::nullopt, std::nullopt) == "Config default applies");
    // A filament K no lane could hold is not offered as what applies.
    CHECK(lane_k_note(std::nullopt, "", std::nullopt, 9.0f) == "Config default applies");
}

TEST_CASE("a K entered on a lane belongs to the nozzle of the extruder it feeds", "[lane_pa]") {
    using helix::lane_pa::lane_k_extruder;
    using helix::lane_pa::ToolFeed;
    const std::vector<ToolFeed> hub = {{-1, "extruder"}, {-1, "extruder"}, {-1, "extruder"}};
    CHECK(lane_k_extruder(2, 2, hub) == std::optional<std::string>("extruder"));
    // A lane mapped to no tool: the one extruder, else no nozzle anyone can name.
    CHECK(lane_k_extruder(1, -1, hub) == std::optional<std::string>("extruder"));
    CHECK(lane_k_extruder(1, -1, {}) == std::optional<std::string>("extruder"));
    const std::vector<ToolFeed> unfixed = {{-1, "extruder"}, {-1, "extruder1"}};
    CHECK(lane_k_extruder(0, 1, unfixed) == std::optional<std::string>("extruder1"));
    CHECK_FALSE(lane_k_extruder(0, -1, unfixed).has_value());

    // Heads in slot order; ASSIGN_TOOL moved T0 onto the second head and T1 onto the first.
    const std::vector<ToolFeed> heads = {{0, "extruder"}, {1, "extruder1"}};
    CHECK(lane_k_extruder(1, 0, heads) == std::optional<std::string>("extruder1"));
    CHECK(lane_k_extruder(0, 1, heads) == std::optional<std::string>("extruder"));
    // Heads numbered T0, T2, T3: file tool 2 is the second head, on slot 1.
    const std::vector<ToolFeed> gapped = {{0, "extruder"}, {1, "extruder1"}, {2, "extruder2"}};
    CHECK(lane_k_extruder(1, 2, gapped) == std::optional<std::string>("extruder1"));
    CHECK(lane_k_extruder(2, 3, gapped) == std::optional<std::string>("extruder2"));
}
