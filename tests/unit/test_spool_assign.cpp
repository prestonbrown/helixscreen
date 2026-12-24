// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lane_spool_history.h"
#include "moonraker_error.h"
#include "spool_assign.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::spool_assign;

namespace {

SpoolInfo spool(int id, const char* vendor, const char* material, const char* name,
                const char* hex) {
    SpoolInfo s;
    s.id = id;
    s.vendor = vendor;
    s.material = material;
    s.filament_name = name;
    s.color_hex = hex;
    return s;
}

std::vector<int> ids_of(const std::vector<RankedSpool>& ranked,
                        const std::vector<SpoolInfo>& spools) {
    std::vector<int> out;
    for (const auto& r : ranked) {
        out.push_back(spools[r.index].id);
    }
    return out;
}

} // namespace

TEST_CASE("exact matches come before close ones, each kept in recency order", "[spool-assign]") {
    const std::vector<SpoolInfo> spools = {
        spool(1, "Polymaker", "PLA+", "", "#FFFFFF"), // close: material
        spool(2, "Polymaker", "PLA", "", "#FFFFFF"),  // exact
        spool(3, "Polymaker", "PETG", "", "#FFFFFF"), // different polymer
        spool(4, "polymaker", "pla", "", "#FBFBFB"),  // exact: case, near-identical hex
        spool(5, "Polymaker", "PLA", "", "#E8E8E8"),  // close: color
        spool(6, "Polymaker", "PLA", "", "#1A1A1A"),  // black is not white
    };
    SpoolQuery q;
    q.material = "PLA";
    q.brand = "Polymaker";
    q.color = 0xFFFFFF;
    const auto ranked = rank_spools(q, spools);
    CHECK(ids_of(ranked, spools) == std::vector<int>{2, 4, 1, 5});
    REQUIRE(ranked.size() == 4);
    CHECK(ranked[0].match.kind == MatchKind::Exact);
    CHECK(ranked[2].match.kind == MatchKind::Close);
    CHECK(ranked[2].match.differs.material);
    CHECK_FALSE(ranked[2].match.differs.color);
    CHECK(ranked[3].match.differs.color);
    CHECK_FALSE(ranked[3].match.differs.material);
}

TEST_CASE("brand and product compare loosely: case and whole extra words", "[spool-assign]") {
    SpoolQuery q;
    q.brand = "Polymaker";
    q.product = "White";
    const SpoolMatch polar = match_spool(q, spool(1, "POLYMAKER", "PLA", "Polar White", ""));
    CHECK(polar.kind == MatchKind::Close);
    CHECK(polar.differs.product);
    CHECK_FALSE(polar.differs.brand);
    // A word that merely starts the same is a different product.
    CHECK(match_spool(q, spool(2, "Polymaker", "PLA", "Whitesmoke", "")).kind == MatchKind::None);
    CHECK(match_spool(q, spool(3, "Prusament", "PLA", "White", "")).kind == MatchKind::None);
    CHECK(match_spool(q, spool(4, "Polymaker", "PLA", "white", "")).kind == MatchKind::Exact);
}

TEST_CASE("close_note names what the spool says differently", "[spool-assign]") {
    CloseFields differs;
    CHECK(close_note(differs, SpoolInfo{}, "close: {}", "similar color").empty());
    differs.material = true;
    differs.color = true;
    CHECK(close_note(differs, spool(1, "eSUN", "PLA+", "", "#EEEEEE"), "close: {}",
                     "similar color") == "close: PLA+, similar color");
    CloseFields only_product;
    only_product.product = true;
    CHECK(close_note(only_product, spool(1, "", "", "Polar White", ""), "ähnlich: {}",
                     "similar color") == "ähnlich: Polar White");
}

TEST_CASE("a filament from the lane history keeps the weight of the spool it re-describes",
          "[spool-assign][history]") {
    const SpoolSize staged{0, 1000, 1000};
    SlotInfo lane;
    lane.material = "ASA";
    lane.status = SlotStatus::AVAILABLE;
    lane.remaining_weight_g = 750;
    lane.total_weight_g = 1000;
    SpoolSize got = size_for_history_pick(lane, staged);
    CHECK(got.remaining_g == Catch::Approx(750));
    CHECK(got.total_g == Catch::Approx(1000));

    // A lane reading no weight, and an empty lane, take the staged size.
    lane.remaining_weight_g = -1;
    lane.total_weight_g = -1;
    CHECK(size_for_history_pick(lane, {kPartialChip, 400, 1000}).remaining_g == Catch::Approx(400));
    lane.remaining_weight_g = 750;
    lane.total_weight_g = 1000;
    lane.status = SlotStatus::EMPTY;
    CHECK(size_for_history_pick(lane, staged).remaining_g == Catch::Approx(1000));
}

TEST_CASE("lane history keeps the latest filament first, once", "[spool-assign]") {
    using helix::lane_spool_history::Entry;
    using helix::lane_spool_history::with_recent;
    const Entry pla{"PLA", "Polymaker", "", "", 0xFFFFFF, 1000};
    const Entry petg{"PETG", "eSUN", "", "", 0x1E4FD8, 1000};
    const Entry pla_again{"pla", "polymaker", "", "", 0xFFFFFF, 750};

    auto list = with_recent({}, pla);
    list = with_recent(list, petg);
    REQUIRE(list.size() == 2);
    CHECK(list[0].material == "PETG");

    list = with_recent(list, pla_again);
    REQUIRE(list.size() == 2);
    CHECK(list[0].material == "pla");
    CHECK(list[0].total_weight_g == 750);
    CHECK(list[1].material == "PETG");

    // Same material and brand in another color is another filament.
    const Entry pla_black{"PLA", "Polymaker", "", "", 0x1A1A1A, 1000};
    CHECK(with_recent(list, pla_black).size() == 3);
}

TEST_CASE("a lane history record writes over only what its read saw", "[spool-assign]") {
    using helix::lane_spool_history::base_for_record;
    const nlohmann::json stored =
        nlohmann::json::array({{{"material", "PLA"}}, {{"material", "ABS"}}});
    const auto from_stored = base_for_record(&stored, nullptr);
    REQUIRE(from_stored.has_value());
    CHECK(from_stored->size() == 2);

    // Nothing stored yet: start a history.
    MoonrakerError not_found;
    not_found.type = MoonrakerErrorType::JSON_RPC_ERROR;
    not_found.code = 404;
    not_found.message = "Key 'lane_spool_history' in namespace 'helix-screen' not found";
    const auto fresh = base_for_record(nullptr, &not_found);
    REQUIRE(fresh.has_value());
    CHECK(fresh->empty());

    // A read that failed otherwise writes nothing, or it would wipe the history.
    MoonrakerError timeout;
    timeout.type = MoonrakerErrorType::TIMEOUT;
    timeout.message = "Request timed out";
    CHECK_FALSE(base_for_record(nullptr, &timeout).has_value());
}

TEST_CASE("the spool list builds at most its row cap, best first", "[spool-assign]") {
    std::vector<SpoolInfo> many;
    for (int i = 0; i < 100; ++i) {
        many.push_back(spool(i + 1, "Polymaker", "PLA", "", "#FFFFFF"));
    }
    const auto ranked = rank_spools(SpoolQuery{}, many);
    REQUIRE(ranked.size() == kMaxListedSpools);
    CHECK(many[ranked.front().index].id == 1);
}

TEST_CASE("a product that names its material spares the line under it the repeat",
          "[spool-assign]") {
    CHECK(product_names_material("Polymaker PolyLite ASA", "ASA"));
    CHECK(product_names_material("eSUN petg-cf", "PETG-CF"));
    CHECK(product_names_material("ASA", "ASA"));
    // Not a whole word, or not there at all.
    CHECK_FALSE(product_names_material("Polymaker Basic", "PLA"));
    CHECK_FALSE(product_names_material("Polymaker PLAtinum", "PLA"));
    CHECK_FALSE(product_names_material("Polymaker", ""));
}

TEST_CASE("the spool tiles lead with favorites and top up with the common spools",
          "[spool-assign][favorites]") {
    const auto& common = common_spools();
    SECTION("no favorites: the common spools, a color at a time") {
        const auto tiles = spool_tiles({});
        REQUIRE(tiles.size() == kSpoolTiles);
        for (const auto& t : tiles) {
            CHECK_FALSE(t.favorite());
        }
        CHECK(std::string(common[tiles[0].common].material) == "PLA");
        CHECK(common[tiles[0].common].rgb == tiles[0].rgb);
        CHECK(std::string(common[tiles[1].common].material) == "PETG");
        CHECK(tiles[1].rgb == tiles[0].rgb);
        CHECK(std::string(common[tiles[4].common].material) == "PLA");
        CHECK(tiles[4].rgb != tiles[0].rgb);
    }
    SECTION("more favorites than tiles: the first in star order") {
        std::vector<FavoriteTile> favs = {{"Polymaker", "PolyLite ASA", "poly-asa"}};
        for (int i = 1; i < 15; ++i) {
            favs.push_back({"Brand", "F" + std::to_string(i), "id" + std::to_string(i)});
        }
        const auto tiles = spool_tiles(favs);
        REQUIRE(tiles.size() == kSpoolTiles);
        CHECK(tiles[0].product_id == "poly-asa");
        CHECK(tiles[0].label == "Polymaker PolyLite ASA");
        CHECK(tiles.back().product_id == "id11");
    }
    SECTION("fewer favorites than tiles: the common spools fill the rest") {
        const auto tiles = spool_tiles({{"Bambu Lab", "Bambu PLA", "bambu-pla"}});
        REQUIRE(tiles.size() == kSpoolTiles);
        CHECK(tiles[0].favorite());
        CHECK_FALSE(tiles[1].favorite());
        CHECK(tiles[1].label == "Generic PLA");
    }
}

TEST_CASE("a firmware-kept backup becomes one runout line", "[spool-assign][lane_runout]") {
    using Availability = helix::printer::EndlessSpoolAvailability;
    using Enabled = helix::printer::EndlessSpoolEnabled;
    struct Row {
        Availability available;
        Enabled enabled;
        std::optional<int> backup; // nullopt: the firmware chooses at runout (the U1)
        RunoutLine line;
    };
    const Row rows[] = {
        {Availability::Available, Enabled::On, 2, RunoutLine::Continues},
        {Availability::Available, Enabled::On, -1, RunoutLine::NoMatch},
        {Availability::Available, Enabled::On, std::nullopt, RunoutLine::FirmwareChooses},
        {Availability::Available, Enabled::OnWithoutBackup, std::nullopt, RunoutLine::NoMatch},
        {Availability::Available, Enabled::Off, 2, RunoutLine::Off},
        {Availability::Available, Enabled::Unknown, 2, RunoutLine::None},
        {Availability::Unsupported, Enabled::On, 2, RunoutLine::None},
    };
    for (const Row& r : rows) {
        CAPTURE(static_cast<int>(r.available), static_cast<int>(r.enabled), r.backup.value_or(-2));
        helix::printer::EndlessSpoolCapabilities caps;
        caps.availability = r.available;
        caps.enabled = r.enabled;
        CHECK(runout_line(caps, r.backup) == r.line);
    }
}

TEST_CASE("a lane and its registry spool write each other's material, color and weights",
          "[spool-assign][local_spools]") {
    SlotInfo lane;
    lane.material = "PETG";
    lane.brand = "Prusament";
    lane.spool_name = "Azure";
    lane.color_rgb = 0x2E7BE6;
    lane.total_weight_g = 750;
    lane.remaining_weight_g = 300;

    // Added by hand: the new record takes the lane's.
    const SpoolInfo draft = spool_drafted_from_lane(lane);
    CHECK(draft.material == "PETG");
    CHECK(draft.vendor == "Prusament");
    CHECK(draft.filament_name == "Azure");
    CHECK(draft.color_hex == "2E7BE6");
    CHECK(draft.initial_weight_g == 750);
    CHECK(draft.remaining_weight_g == 300);

    // Edited from the lane: the identity is written, the weights are left alone.
    SpoolInfo record;
    record.id = 4;
    record.local_registry = true;
    record.material = "PLA";
    record.vendor = "Polymaker";
    record.filament_name = "PolyTerra";
    record.color_hex = "E63A2E";
    record.remaining_weight_g = 800;
    record.initial_weight_g = 1000;
    const SpoolInfo edited = spool_edited_by_lane(record, lane);
    CHECK(edited.material == "PETG");
    CHECK(edited.vendor == "Prusament");
    CHECK(edited.filament_name == "Azure");
    CHECK(edited.color_hex == "2E7BE6");
    CHECK(edited.remaining_weight_g == 800);

    // A lane that states the record's own color, or none, leaves its text as it was.
    lane.color_rgb = 0xE63A2E;
    CHECK(spool_edited_by_lane(record, lane).color_hex == "E63A2E");
    lane.color_rgb = kAmsDefaultSlotColor;
    CHECK(spool_edited_by_lane(record, lane).color_hex == "E63A2E");
    CHECK(spool_drafted_from_lane(lane).color_hex.empty());

    // The form's "Generic" is no maker, so a record without one stays without.
    SpoolInfo unbranded = record;
    unbranded.vendor.clear();
    lane.brand = "Generic";
    CHECK(spool_edited_by_lane(unbranded, lane).vendor.empty());
    CHECK(spool_edited_by_lane(record, lane).vendor == "Generic");
    CHECK(spool_drafted_from_lane(lane).vendor.empty());

    // No stated weight is a full spool of the default size; a remaining weight cannot
    // exceed the full one.
    lane.total_weight_g = -1;
    lane.remaining_weight_g = -1;
    const SpoolInfo unweighed = spool_drafted_from_lane(lane);
    CHECK(unweighed.initial_weight_g == kDefaultSpoolGrams);
    CHECK(unweighed.remaining_weight_g == kDefaultSpoolGrams);
    lane.total_weight_g = 500;
    lane.remaining_weight_g = 900;
    CHECK(spool_drafted_from_lane(lane).remaining_weight_g == 500);
}
