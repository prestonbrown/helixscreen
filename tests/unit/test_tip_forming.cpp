// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tip_forming.cpp
 * @brief The tip forming tuner's model: hotend zones, suggestions, the change a
 *        judged tip implies, and the command and config lines (#2187).
 *
 * Run with: ./build/bin/helix-tests "[tip_forming]"
 */

#include "tip_forming.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::tip;
using Catch::Approx;

namespace {

/// TZ V6 2.0 as measured: nozzle tip to block top 21, block top to heatsink top 24.5,
/// heatsink 19.
HotendZones tz_v6() {
    return *hotend_zones({21.0f, 24.5f, 19.0f});
}

/// The values that cleared the V0's Y splitter with PLA at 220 C.
TipFormValues v0_tuned() {
    TipFormValues v;
    v.toolchange_temp = 190;
    v.unloading_speed_start = 80;
    v.unloading_speed = 40;
    v.cooling_tube_position = 27;
    v.cooling_tube_length = 12;
    v.cooling_moves = 8;
    v.ramming_volume = 0;
    return v;
}

bool has_change(const TipAdjustment& a, TipKey key, float from, float to) {
    for (const auto& c : a.changes) {
        if (c.key == key && c.from == Approx(from) && c.to == Approx(to)) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("hotend zones are heights above the nozzle tip", "[tip_forming]") {
    const HotendZones z = tz_v6();
    CHECK(z.block_top_mm == Approx(21.0f));
    CHECK(z.sink_bottom_mm == Approx(26.5f));
    CHECK(z.sink_top_mm == Approx(45.5f));
}

TEST_CASE("a heatsink taller than the span above the block has no zones", "[tip_forming]") {
    CHECK_FALSE(hotend_zones({21.0f, 24.5f, 30.0f}).has_value());
    CHECK_FALSE(hotend_zones({0.0f, 24.5f, 19.0f}).has_value());
}

TEST_CASE("the shipped profile is the measured TZ V6 2.0", "[tip_forming]") {
    REQUIRE_FALSE(hotend_profiles().empty());
    const auto p = find_hotend_profile("tz_v6_2");
    REQUIRE(p.has_value());
    CHECK(p->geometry.heatsink_mm == Approx(19.0f));
    CHECK_FALSE(find_hotend_profile(kCustomHotendId).has_value());
}

TEST_CASE("the suggestion for a TZ V6 2.0 is the V0's tuned values", "[tip_forming]") {
    const TipFormValues afc_defaults;
    const TipFormValues v = suggest(tz_v6(), 220, afc_defaults);
    CHECK(v.cooling_tube_position == Approx(27.0f));
    CHECK(v.cooling_tube_length == Approx(12.0f));
    CHECK(v.toolchange_temp == Approx(190.0f));
    CHECK(v.unloading_speed_start == Approx(80.0f));
    CHECK(v.unloading_speed == Approx(40.0f));
    CHECK(v.cooling_moves == 8);
    CHECK(v.ramming_volume == Approx(0.0f));
    CHECK(v.initial_cooling_speed == Approx(10.0f));
    CHECK(v.final_cooling_speed == Approx(50.0f));
    CHECK(same_values(v, v0_tuned()));
}

TEST_CASE("a short heatsink gets a shorter stroke inside it", "[tip_forming]") {
    const auto z = hotend_zones({21.0f, 20.0f, 12.0f});
    REQUIRE(z.has_value());
    const TipFormValues v = suggest(*z, 220, TipFormValues{});
    CHECK(v.cooling_tube_position == Approx(29.0f));
    CHECK(v.cooling_tube_length == Approx(8.0f));
    CHECK(cooling_span(v).high_mm <= z->sink_top_mm);
}

TEST_CASE("the cooling span runs from the position to position plus length", "[tip_forming]") {
    const CoolingSpan s = cooling_span(v0_tuned());
    CHECK(s.low_mm == Approx(27.0f));
    CHECK(s.high_mm == Approx(39.0f));
}

TEST_CASE("a clean taper keeps every value", "[tip_forming]") {
    const TipAdjustment a = adjust(v0_tuned(), TipShape::CleanTaper, tz_v6(), 220, 180);
    CHECK(a.changes.empty());
    CHECK_FALSE(a.at_limit);
    CHECK(same_values(a.next, v0_tuned()));
}

TEST_CASE("a long hair turns on the skinny dip into the melt zone", "[tip_forming]") {
    const TipAdjustment a = adjust(v0_tuned(), TipShape::LongHair, tz_v6(), 220, 180);
    CHECK(a.next.use_skinnydip);
    CHECK(a.next.skinnydip_distance == Approx(20.0f));
    CHECK(a.next.dip_insertion_speed == Approx(30.0f));
    CHECK(a.next.dip_extraction_speed == Approx(70.0f));
    CHECK(has_change(a, TipKey::UseSkinnydip, 0, 1));
    CHECK_FALSE(a.at_limit);
}

TEST_CASE("a long hair with the skinny dip already on is at the limit", "[tip_forming]") {
    TipFormValues v = v0_tuned();
    v.use_skinnydip = true;
    const TipAdjustment a = adjust(v, TipShape::LongHair, tz_v6(), 220, 180);
    CHECK(a.at_limit);
    CHECK(a.changes.empty());
    CHECK(same_values(a.next, v));
}

TEST_CASE("a fat ribbed tip drops ramming first", "[tip_forming]") {
    TipFormValues v = v0_tuned();
    v.ramming_volume = 10;
    const TipAdjustment a = adjust(v, TipShape::FatRibbed, tz_v6(), 220, 180);
    CHECK(a.next.ramming_volume == Approx(5.0f));
    CHECK(a.next.cooling_tube_position == Approx(27.0f));
    CHECK(has_change(a, TipKey::RammingVolume, 10, 5));
}

TEST_CASE("a fat ribbed tip with no ramming moves the cooling span up", "[tip_forming]") {
    const TipAdjustment a = adjust(v0_tuned(), TipShape::FatRibbed, tz_v6(), 220, 180);
    CHECK(a.next.cooling_tube_position == Approx(29.0f));
    CHECK(has_change(a, TipKey::CoolingTubePosition, 27, 29));
}

TEST_CASE("a fat ribbed tip never pushes the span past the heatsink top", "[tip_forming]") {
    TipFormValues v = v0_tuned();
    v.cooling_tube_position = 34; // 36 + 12 = 48 > 45.5
    const TipAdjustment a = adjust(v, TipShape::FatRibbed, tz_v6(), 220, 180);
    CHECK(a.at_limit);
    CHECK(a.next.cooling_tube_position == Approx(34.0f));
}

TEST_CASE("a blob adds cooling moves and cools down further", "[tip_forming]") {
    const TipAdjustment a = adjust(v0_tuned(), TipShape::Blob, tz_v6(), 220, 180);
    CHECK(a.next.cooling_moves == 10);
    CHECK(a.next.toolchange_temp == Approx(185.0f));
    CHECK(has_change(a, TipKey::CoolingMoves, 8, 10));
    CHECK(has_change(a, TipKey::ToolchangeTemp, 190, 185));
}

TEST_CASE("a blob with no cool-down set starts one under the print temperature", "[tip_forming]") {
    TipFormValues v = v0_tuned();
    v.toolchange_temp = 0;
    const TipAdjustment a = adjust(v, TipShape::Blob, tz_v6(), 220, 180);
    CHECK(a.next.toolchange_temp == Approx(210.0f));
}

TEST_CASE("a blob never cools below the material's floor", "[tip_forming]") {
    TipFormValues v = v0_tuned();
    v.toolchange_temp = 182;
    const TipAdjustment a = adjust(v, TipShape::Blob, tz_v6(), 220, 180);
    CHECK(a.next.toolchange_temp == Approx(180.0f));
    CHECK(a.next.cooling_moves == 10);
}

TEST_CASE("a blob at the most moves and the floor is at the limit", "[tip_forming]") {
    TipFormValues v = v0_tuned();
    v.cooling_moves = kMaxCoolingMoves;
    v.toolchange_temp = 180;
    const TipAdjustment a = adjust(v, TipShape::Blob, tz_v6(), 220, 180);
    CHECK(a.at_limit);
    CHECK(a.changes.empty());
}

TEST_CASE("the runtime command carries every value", "[tip_forming]") {
    CHECK(set_command(v0_tuned()) ==
          "SET_TIP_FORMING RAMMING_VOLUME=0 TOOLCHANGE_TEMP=190 UNLOADING_SPEED_START=80 "
          "UNLOADING_SPEED=40 COOLING_TUBE_POSITION=27 COOLING_TUBE_LENGTH=12 "
          "INITIAL_COOLING_SPEED=10 FINAL_COOLING_SPEED=50 SKINNYDIP_DISTANCE=4 "
          "DIP_INSERTION_SPEED=4 DIP_EXTRACTION_SPEED=4 MELT_ZONE_PAUSE=4 "
          "COOLING_ZONE_PAUSE=4 COOLING_MOVES=8 USE_SKINNYDIP=false");
    TipFormValues dip = v0_tuned();
    dip.use_skinnydip = true;
    CHECK(set_command(dip).find("USE_SKINNYDIP=true") != std::string::npos);
}

TEST_CASE("config lines name only the values that changed", "[tip_forming]") {
    // AFC.cfg as shipped: 40 / 15 mm/s pulls, 35 / 10 span, 4 moves, no cool-down.
    TipFormValues shipped;
    shipped.unloading_speed_start = 40;
    shipped.unloading_speed = 15;
    const auto lines = config_lines(v0_tuned(), shipped);
    std::vector<std::string> keys;
    for (const auto& l : lines) {
        keys.push_back(l.first);
    }
    CHECK(keys == std::vector<std::string>{"toolchange_temp", "unloading_speed_start",
                                           "unloading_speed", "cooling_tube_position",
                                           "cooling_tube_length", "cooling_moves"});
    CHECK(lines.back().second == "8");
    TipFormValues dip = shipped;
    dip.use_skinnydip = true;
    CHECK(config_lines(dip, shipped) ==
          std::vector<std::pair<std::string, std::string>>{{"use_skinnydip", "True"}});
}

TEST_CASE("settings fill only the keys they name", "[tip_forming]") {
    const auto v = values_from_settings(
        nlohmann::json{{"cooling_moves", 8}, {"toolchange_temp", 190.0}, {"use_skinnydip", true}});
    CHECK(v.cooling_moves == 8);
    CHECK(v.toolchange_temp == Approx(190.0f));
    CHECK(v.use_skinnydip);
    CHECK(v.cooling_tube_position == Approx(35.0f));
    CHECK(v.unloading_speed == Approx(18.0f));
    CHECK(same_values(values_from_settings(nlohmann::json()), TipFormValues{}));
}
