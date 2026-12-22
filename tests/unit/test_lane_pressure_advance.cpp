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

TEST_CASE("a lane's K beats its filament's K", "[pa][lane_pa]") {
    Inputs in = idle_with_lane(0.032f);
    in.filament_k = 0.028f;
    const Decision d = decide_activation(in);
    CHECK(d.skip == Skip::None);
    CHECK(d.source == Source::Lane);
    CHECK(d.k == std::optional<float>(0.032f));
}

TEST_CASE("the filament's K applies when the lane has none", "[pa][lane_pa]") {
    Inputs in;
    in.filament_k = 0.028f;
    const Decision d = decide_activation(in);
    CHECK(d.source == Source::Filament);
    CHECK(d.k == std::optional<float>(0.028f));
}

TEST_CASE("a lane's K found on another nozzle falls to the filament's", "[pa][lane_pa]") {
    Inputs in = idle_with_lane(0.032f, 0.4);
    in.filament_k = 0.028f;
    in.nozzle_mm = 0.6;
    const Decision d = decide_activation(in);
    CHECK(d.source == Source::Filament);
    CHECK(d.k == std::optional<float>(0.028f));

    in.nozzle_mm = 0.4;
    CHECK(decide_activation(in).source == Source::Lane);
}

TEST_CASE("an unknown nozzle lets the lane's K apply", "[pa][lane_pa]") {
    Inputs unknown_tuned = idle_with_lane(0.032f, std::nullopt);
    unknown_tuned.nozzle_mm = 0.6;
    CHECK(decide_activation(unknown_tuned).source == Source::Lane);

    Inputs unknown_now = idle_with_lane(0.032f, 0.4);
    CHECK(decide_activation(unknown_now).source == Source::Lane);
}

TEST_CASE("nozzle sizes compare to two decimals", "[pa][lane_pa]") {
    CHECK(nozzle_matches(0.4, 0.4));
    CHECK(nozzle_matches(0.4, 0.4000001));
    CHECK_FALSE(nozzle_matches(0.4, 0.6));
    CHECK_FALSE(nozzle_matches(0.4, 0.42));
}

TEST_CASE("an invalid lane K is no K", "[pa][lane_pa]") {
    Inputs in = idle_with_lane(5.0f);
    in.filament_k = 0.028f;
    CHECK(decide_activation(in).source == Source::Filament);
    in.filament_k.reset();
    CHECK(decide_activation(in).skip == Skip::NothingSaved);
    CHECK(valid_k(0.0f));
    CHECK(valid_k(kMaxK));
    CHECK_FALSE(valid_k(kMaxK + 0.01f));
    CHECK_FALSE(valid_k(-0.001f));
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
    TableInput none = lane_input("lane5", Inputs{});

    const auto rows = build_table({a, b, c, d, none}, JobFacts{false, "x.gcode"});
    REQUIRE(rows.size() == 4);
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
}

TEST_CASE("a file that sets pressure advance gets no table", "[pa][lane_pa]") {
    TableInput a = lane_input("lane1", idle_with_lane(0.03f));
    CHECK(build_table({a}, JobFacts{true, "x.gcode"}).empty());
    CHECK(build_table({a}, JobFacts{false, "x.gcode"}).size() == 1);
}

TEST_CASE("a table skips a lane on a nonlinear extruder or one a tag reader owns",
          "[pa][lane_pa]") {
    Inputs nonlinear = idle_with_lane(0.03f);
    nonlinear.nonlinear_model = true;
    Inputs owned = idle_with_lane(0.03f);
    owned.owned_elsewhere = true;
    const auto rows = build_table({lane_input("lane1", nonlinear), lane_input("lane2", owned),
                                   lane_input("lane3", idle_with_lane(0.03f))},
                                  JobFacts{false, "x.gcode"});
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].lane == "lane3");
}

TEST_CASE("a table row honors the nozzle check, then falls back", "[pa][lane_pa]") {
    Inputs in = idle_with_lane(0.03f, 0.4);
    in.nozzle_mm = 0.6;
    TableInput t = lane_input("lane1", in);
    t.config_k = 0.06f;
    const auto rows = build_table({t}, JobFacts{false, "x.gcode"});
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].source == "config");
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
}

TEST_CASE("a tool changer's lane K goes to the head its slot feeds, whatever T number it has",
          "[lane_pa]") {
    using helix::lane_pa::lane_k_extruder;
    using helix::lane_pa::ToolFeed;
    // Heads in slot order; ASSIGN_TOOL moved T0 onto the second head and T1 onto the first.
    const std::vector<ToolFeed> heads = {{0, "extruder"}, {1, "extruder1"}};
    CHECK(lane_k_extruder(1, 0, heads) == std::optional<std::string>("extruder1"));
    CHECK(lane_k_extruder(0, 1, heads) == std::optional<std::string>("extruder"));
    // Heads numbered T0, T2, T3: file tool 2 is the second head, on slot 1.
    const std::vector<ToolFeed> gapped = {{0, "extruder"}, {1, "extruder1"}, {2, "extruder2"}};
    CHECK(lane_k_extruder(1, 2, gapped) == std::optional<std::string>("extruder1"));
    CHECK(lane_k_extruder(2, 3, gapped) == std::optional<std::string>("extruder2"));
}
