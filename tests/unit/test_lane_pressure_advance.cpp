// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Which pressure advance K a lane gets: the activation decision and the job's table.
#include "lane_pressure_advance.h"

#include "../catch_amalgamated.hpp"

using namespace helix::lane_pa;

namespace {

Inputs idle_with_lane(float k, std::optional<double> nozzle = std::nullopt) {
    Inputs in;
    in.lane = LaneK{k, nozzle};
    return in;
}

TableInput lane_input(const std::string& name, Inputs in) {
    TableInput t;
    t.lane = name;
    t.extruder = "extruder";
    t.in = std::move(in);
    return t;
}

} // namespace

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

TEST_CASE("an activation applies only while idle, on a classic model, with a saved K",
          "[pa][lane_pa]") {
    Inputs base = idle_with_lane(0.04f);
    CHECK(decide_activation(base).skip == Skip::None);

    Inputs printing = base;
    printing.printing = true;
    CHECK(decide_activation(printing).skip == Skip::Printing);
    CHECK_FALSE(decide_activation(printing).k.has_value());

    // A spool tag reader's PA override sets K for the spools it reads.
    Inputs owned = base;
    owned.owned_elsewhere = true;
    CHECK(decide_activation(owned).skip == Skip::OwnedElsewhere);

    // A nonlinear model would take the classic K as its linear_advance.
    Inputs nonlinear = base;
    nonlinear.nonlinear_model = true;
    CHECK(decide_activation(nonlinear).skip == Skip::NonlinearModel);

    CHECK(decide_activation(Inputs{}).skip == Skip::NothingSaved);

    // Printing outranks nothing saved: the reason names the first thing in the way.
    Inputs printing_nothing;
    printing_nothing.printing = true;
    CHECK(decide_activation(printing_nothing).skip == Skip::Printing);
}

TEST_CASE("a K the extruder already runs is not sent again", "[pa][lane_pa]") {
    Inputs in = idle_with_lane(0.0320f);
    in.live_k = 0.032001f;
    CHECK(decide_activation(in).skip == Skip::AlreadyApplied);
    in.live_k = 0.0322f;
    CHECK(decide_activation(in).skip == Skip::None);
    in.live_k = 0.03204f; // inside 5e-5
    CHECK(decide_activation(in).skip == Skip::AlreadyApplied);
    in.live_k = 0.03206f; // outside
    CHECK(decide_activation(in).skip == Skip::None);
}

TEST_CASE("table rows fall back lane, filament, material, config", "[pa][lane_pa]") {
    Inputs lane_k = idle_with_lane(0.03f);
    Inputs filament_only;
    filament_only.filament_k = 0.04f;
    Inputs other_nozzle = idle_with_lane(0.03f, 0.4);
    other_nozzle.nozzle_mm = 0.6;
    Inputs nonlinear = idle_with_lane(0.03f);
    nonlinear.nonlinear_model = true;
    Inputs owned = idle_with_lane(0.03f);
    owned.owned_elsewhere = true;

    TableInput a = lane_input("lane1", lane_k);
    a.material_k = 0.05f;
    a.config_k = 0.06f;
    TableInput b = lane_input("lane2", filament_only);
    b.material_k = 0.05f;
    b.config_k = 0.06f;
    TableInput c = lane_input("lane3", Inputs{});
    c.material_k = 0.05f;
    c.config_k = 0.06f;
    TableInput d = lane_input("lane4", Inputs{});
    d.config_k = 0.06f;
    TableInput e = lane_input("lane5", other_nozzle);
    e.config_k = 0.06f;
    // No row: nothing saved, a nonlinear extruder, a lane a tag reader owns.
    const auto rows = build_table({a, b, c, d, e, lane_input("lane6", Inputs{}),
                                   lane_input("lane7", nonlinear), lane_input("lane8", owned)},
                                  JobFacts{false, "x.gcode"});
    REQUIRE(rows.size() == 5);
    CHECK(rows[0].lane == "lane1");
    CHECK(rows[0].k == 0.03f);
    CHECK(rows[0].source == "lane");
    CHECK(rows[1].k == 0.04f);
    CHECK(rows[1].source == "filament");
    CHECK(rows[2].k == 0.05f);
    CHECK(rows[2].source == "material");
    CHECK(rows[3].k == 0.06f);
    CHECK(rows[3].source == "config");
    CHECK(rows[3].extruder == "extruder");
    CHECK(rows[4].source == "config");

    // A file that sets pressure advance itself gets no table.
    CHECK(build_table({a}, JobFacts{true, "x.gcode"}).empty());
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
