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

TEST_CASE("an empty form lists every spool in recency order", "[spool-assign]") {
    const std::vector<SpoolInfo> spools = {
        spool(7, "Polymaker", "PLA", "PolyTerra Charcoal", "#333333"),
        spool(3, "eSUN", "PETG", "PETG Blue", "#1E4FD8"),
    };
    SpoolQuery q;
    q.brand = "Generic"; // the brand dropdown's unset value
    REQUIRE(q.empty());
    CHECK(ids_of(rank_spools(q, spools), spools) == std::vector<int>{7, 3});
}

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

TEST_CASE("color matching goes by perceived distance on the hex, not the name", "[spool-assign]") {
    SpoolQuery q;
    q.color = 0x1E4FD8; // a blue
    // Named "Red" but the hex is the same blue: matches exactly.
    CHECK(match_spool(q, spool(1, "", "", "Red", "#1E4FD8")).kind == MatchKind::Exact);
    // A slightly lighter blue is close.
    CHECK(match_spool(q, spool(2, "", "", "", "#3A66E8")).kind == MatchKind::Close);
    // Orange is no match at all.
    CHECK(match_spool(q, spool(3, "", "", "", "#FF9800")).kind == MatchKind::None);
    // A spool with no colour cannot satisfy a form that sets one.
    CHECK(match_spool(q, spool(4, "", "", "", "")).kind == MatchKind::None);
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

TEST_CASE("common spools: four materials by three colors, until a few spools exist",
          "[spool-assign]") {
    const auto& common = common_spools();
    REQUIRE(common.size() == 12);
    CHECK(std::string(common[0].material) == "PLA");
    CHECK(common[0].rgb == 0x1A1A1A);
    CHECK(std::string(common[4].material) == "PETG");
    CHECK(std::string(common[4].color_name) == "White");
    CHECK(std::string(common[11].material) == "ASA");
    CHECK(common[11].rgb == 0x7F7F7F);
}

TEST_CASE("a lane with a spool opens to Edit, an empty one to Assign", "[spool-assign]") {
    SlotInfo empty;
    CHECK(screen_for_lane(empty) == LaneScreen::Assign);
    SlotInfo described;
    described.material = "PETG";
    CHECK(screen_for_lane(described) == LaneScreen::Edit);
    SlotInfo linked;
    linked.spoolman_id = 12;
    CHECK(screen_for_lane(linked) == LaneScreen::Edit);
    SlotInfo registry;
    helix::set_spool_link(registry, helix::LinkedSpool::local(12));
    CHECK(screen_for_lane(registry) == LaneScreen::Edit);
    SlotInfo ran_out = described;
    ran_out.spoolman_id = 12;
    ran_out.status = SlotStatus::EMPTY;
    CHECK(screen_for_lane(ran_out) == LaneScreen::Assign);
    // A tagless spool: filament reported, nothing recorded.
    SlotInfo tagless;
    tagless.status = SlotStatus::AVAILABLE;
    CHECK(screen_for_lane(tagless) == LaneScreen::Edit);
    SlotInfo unrecorded_empty;
    unrecorded_empty.status = SlotStatus::EMPTY;
    CHECK(screen_for_lane(unrecorded_empty) == LaneScreen::Assign);
}

TEST_CASE("an open editor follows its lane between the summary and the empty page",
          "[spool-assign]") {
    // A spool fed into a lane shown empty opens its summary; a runout under
    // the summary shows the lane empty.
    CHECK(page_after_lane_change(EditorPage::Empty, false, LaneScreen::Edit) ==
          LaneFollow::ToSummary);
    CHECK(page_after_lane_change(EditorPage::Summary, false, LaneScreen::Assign) ==
          LaneFollow::ToEmpty);
    // Already on the lane's own page.
    CHECK(page_after_lane_change(EditorPage::Empty, false, LaneScreen::Assign) == LaneFollow::Stay);
    CHECK(page_after_lane_change(EditorPage::Summary, false, LaneScreen::Edit) == LaneFollow::Stay);
    // Never while the user edits, nor off a list or a form.
    CHECK(page_after_lane_change(EditorPage::Empty, true, LaneScreen::Edit) == LaneFollow::Stay);
    CHECK(page_after_lane_change(EditorPage::Summary, true, LaneScreen::Assign) ==
          LaneFollow::Stay);
    CHECK(page_after_lane_change(EditorPage::Other, false, LaneScreen::Edit) == LaneFollow::Stay);
    CHECK(page_after_lane_change(EditorPage::Other, false, LaneScreen::Assign) == LaneFollow::Stay);
}

TEST_CASE("Assign Spool's size starts from what the lane reads", "[spool-assign]") {
    const auto check = [](SpoolSize got, int chip, float remaining, float total) {
        CHECK(got.chip == chip);
        CHECK(got.remaining_g == Catch::Approx(remaining));
        CHECK(got.total_g == Catch::Approx(total));
    };
    check(size_for_reading(-1, -1), 0, 1000, 1000);              // unknown: a full 1 kg spool
    check(size_for_reading(750, 750), 1, 750, 750);              // a full 750 g spool
    check(size_for_reading(640, 1000), kPartialChip, 640, 1000); // part used
    check(size_for_reading(0, 1000), kPartialChip, 0, 1000);     // metered empty stays empty
    check(size_for_reading(300, -1), kPartialChip, 300, 1000);   // no total: a 1 kg spool's
    check(size_for_reading(-1, 250), 2, 250, 250);               // only a total: full
    check(size_for_reading(500, 500), kPartialChip, 500, 500);   // full, but no chip's size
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

TEST_CASE("a lane history row states no remaining weight", "[spool-assign][history]") {
    helix::lane_spool_history::Entry entry;
    entry.material = "ASA";
    entry.total_weight_g = 1000;
    const SpoolInfo row = helix::lane_spool_history::as_spool(entry);
    CHECK_FALSE(row.remaining_known());
    CHECK(row.initial_weight_g == Catch::Approx(1000));
}

TEST_CASE("lane history keeps the latest filament first, once, and caps its length",
          "[spool-assign]") {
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

    std::vector<Entry> full;
    for (int i = 0; i < 12; ++i) {
        full.push_back({"PLA", "Brand" + std::to_string(i), "", "", 0, 0});
    }
    const auto capped = with_recent(full, petg);
    REQUIRE(capped.size() == 12);
    CHECK(capped.front().material == "PETG");
    CHECK(capped.back().brand == "Brand10");
}

TEST_CASE("lane history records only a lane holding a material", "[spool-assign]") {
    SlotInfo empty;
    CHECK_FALSE(helix::lane_spool_history::entry_from_slot(empty).has_value());
    SlotInfo lane;
    lane.material = "ASA";
    lane.brand = "Generic";
    lane.color_rgb = 0x7F7F7F;
    const auto entry = helix::lane_spool_history::entry_from_slot(lane);
    REQUIRE(entry.has_value());
    CHECK(entry->brand.empty());
    CHECK(entry->color_rgb == 0x7F7F7F);
}

TEST_CASE("lane history round-trips through its stored form, capped", "[spool-assign]") {
    using helix::lane_spool_history::Entry;
    std::vector<Entry> list = {{"PETG", "eSUN", "PETG+", "esun-petg", 0x1E4FD8, 1000},
                               {"PLA", "", "", "", 0xFFFFFF, 750}};
    const auto back =
        helix::lane_spool_history::from_json(helix::lane_spool_history::to_json(list));
    REQUIRE(back.size() == 2);
    CHECK(back[0].brand == "eSUN");
    CHECK(back[0].product_name == "PETG+");
    CHECK(back[0].color_rgb == 0x1E4FD8);
    CHECK(back[1].total_weight_g == 750);

    // Junk and material-less entries are skipped; nothing stored reads empty.
    nlohmann::json stored =
        nlohmann::json::array({"junk", {{"brand", "x"}}, {{"material", "ABS"}}});
    const auto parsed = helix::lane_spool_history::from_json(stored);
    REQUIRE(parsed.size() == 1);
    CHECK(parsed[0].material == "ABS");
    CHECK(helix::lane_spool_history::from_json(nlohmann::json()).empty());

    nlohmann::json many = nlohmann::json::array();
    for (int i = 0; i < 20; ++i) {
        many.push_back({{"material", "PLA"}, {"brand", std::to_string(i)}});
    }
    CHECK(helix::lane_spool_history::from_json(many).size() ==
          helix::lane_spool_history::kMaxEntries);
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

TEST_CASE("Undo applies only while the lane holds what the save put in", "[spool-assign]") {
    SlotInfo after;
    after.spoolman_id = 22;
    after.material = "PETG";
    after.brand = "eSUN";
    after.color_rgb = 0x00FF00;
    CHECK(undo_still_applies(after, after));
    SlotInfo weighed = after;
    weighed.remaining_weight_g = 300; // printing used some: still the same spool
    CHECK(undo_still_applies(weighed, after));
    SlotInfo relinked = after;
    relinked.spoolman_id = 23;
    CHECK_FALSE(undo_still_applies(relinked, after));
    SlotInfo registry = after;
    helix::set_spool_link(registry, helix::LinkedSpool::local(5));
    SlotInfo other_registry = after;
    helix::set_spool_link(other_registry, helix::LinkedSpool::local(6));
    CHECK(undo_still_applies(registry, registry));
    CHECK_FALSE(undo_still_applies(other_registry, registry));
    SlotInfo recolored = after;
    recolored.color_rgb = 0x123456;
    CHECK_FALSE(undo_still_applies(recolored, after));
    SlotInfo rematerialed = after;
    rematerialed.material = "PLA";
    CHECK_FALSE(undo_still_applies(rematerialed, after));
}

TEST_CASE("the spool list builds at most its row cap, best first", "[spool-assign]") {
    std::vector<SpoolInfo> many;
    for (int i = 0; i < 100; ++i) {
        many.push_back(spool(i + 1, "Polymaker", "PLA", "", "#FFFFFF"));
    }
    const auto ranked = rank_spools(SpoolQuery{}, many);
    REQUIRE(ranked.size() == kMaxListedSpools);
    CHECK(many[ranked.front().index].id == 1);
    CHECK(rank_spools(SpoolQuery{}, many, 5).size() == 5);
}

TEST_CASE("a multi-color spool matches by its first color", "[spool-assign]") {
    SpoolInfo rainbow = spool(9, "Polymaker", "PLA", "Rainbow", "");
    rainbow.multi_color_hexes = "#FF0000,#00FF00,#0000FF";
    SpoolQuery q;
    q.color = 0xFF0000;
    CHECK(match_spool(q, rainbow).kind == MatchKind::Exact);
    q.color = 0x0000FF;
    CHECK(match_spool(q, rainbow).kind == MatchKind::None);
}

TEST_CASE("a save that changed nothing on the lane leaves nothing to undo", "[spool-assign]") {
    SlotInfo lane;
    lane.spoolman_id = 7;
    lane.material = "PLA";
    lane.brand = "eSUN";
    lane.color_rgb = 0xFFFFFF;
    lane.remaining_weight_g = 600;
    lane.total_weight_g = 1000;
    CHECK_FALSE(save_changed_lane(lane, lane)); // notes, price, location, lot only
    SlotInfo weighed = lane;
    weighed.remaining_weight_g = 550;
    CHECK(save_changed_lane(lane, weighed));
    SlotInfo relinked = lane;
    relinked.spoolman_id = 8;
    CHECK(save_changed_lane(lane, relinked));
    SlotInfo product = lane;
    product.product_name = "PLA+ 2.0";
    CHECK(save_changed_lane(lane, product));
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
    SECTION("two favorites, then the common spools fill the rest") {
        const auto tiles = spool_tiles(
            {{"Polymaker", "PolyLite ASA", "poly-asa"}, {"Bambu Lab", "Bambu PLA", "bambu-pla"}});
        REQUIRE(tiles.size() == kSpoolTiles);
        CHECK(tiles[0].product_id == "poly-asa");
        CHECK(tiles[0].label == "Polymaker PolyLite ASA");
        CHECK(tiles[1].label == "Bambu PLA");
        CHECK(tiles[1].product_id == "bambu-pla");
        CHECK_FALSE(tiles[2].favorite());
        CHECK(tiles[2].label == "Generic PLA");
    }
    SECTION("more favorites than tiles: the first in star order") {
        std::vector<FavoriteTile> favs;
        for (int i = 0; i < 15; ++i) {
            favs.push_back({"Brand", "F" + std::to_string(i), "id" + std::to_string(i)});
        }
        const auto tiles = spool_tiles(favs);
        REQUIRE(tiles.size() == kSpoolTiles);
        CHECK(tiles.front().product_id == "id0");
        CHECK(tiles.back().product_id == "id11");
    }
}

TEST_CASE("a spool tile names its vendor once", "[spool-assign][favorites]") {
    CHECK(spool_tile_label("Generic", "PLA") == "Generic PLA");
    CHECK(spool_tile_label("Creality", "CR-PETG") == "Creality CR-PETG");
    CHECK(spool_tile_label("Bambu Lab", "Bambu ASA") == "Bambu ASA");
    CHECK(spool_tile_label("Polymaker", "Polymaker PolyLite") == "Polymaker PolyLite");
    CHECK(spool_tile_label("", "PLA") == "PLA");
}

TEST_CASE("a firmware-kept backup becomes one runout line", "[spool-assign][lane_runout]") {
    using helix::printer::EndlessSpoolAvailability;
    using helix::printer::EndlessSpoolCapabilities;
    using helix::printer::EndlessSpoolEnabled;
    EndlessSpoolCapabilities caps;
    caps.availability = EndlessSpoolAvailability::Available;
    caps.enabled = EndlessSpoolEnabled::On;
    // Stock CFS, refill on, a matching spool loaded in slot 2.
    CHECK(runout_line(caps, 2) == RunoutLine::Continues);
    // On, but no matching spool.
    CHECK(runout_line(caps, -1) == RunoutLine::NoMatch);
    caps.enabled = EndlessSpoolEnabled::OnWithoutBackup;
    CHECK(runout_line(caps, std::nullopt) == RunoutLine::NoMatch);
    // Off.
    caps.enabled = EndlessSpoolEnabled::Off;
    CHECK(runout_line(caps, 2) == RunoutLine::Off);
    // The firmware chooses at runout time (the U1): no per-slot answer.
    caps.enabled = EndlessSpoolEnabled::On;
    CHECK(runout_line(caps, std::nullopt) == RunoutLine::FirmwareChooses);
    // Nothing to say: unknown, or no such feature.
    caps.enabled = EndlessSpoolEnabled::Unknown;
    CHECK(runout_line(caps, 2) == RunoutLine::None);
    caps.enabled = EndlessSpoolEnabled::On;
    caps.availability = EndlessSpoolAvailability::Unsupported;
    CHECK(runout_line(caps, 2) == RunoutLine::None);
}

TEST_CASE("the lane row opens the lane's settings, else the refill switch, else nothing",
          "[spool-assign][lane_runout]") {
    CHECK(lane_tap(true, true) == LaneTap::LanePage);
    CHECK(lane_tap(true, false) == LaneTap::LanePage);
    CHECK(lane_tap(false, true) == LaneTap::RefillToggle);
    CHECK(lane_tap(false, false) == LaneTap::None);
}

TEST_CASE("a spool of either tracker is named by a key that never meets the other's",
          "[spool-assign][local_spools]") {
    CHECK(spool_key(LinkedSpool::spoolman(12)) == 12);
    CHECK(spool_key(LinkedSpool::local(12)) == -12);
    CHECK(spool_key(LinkedSpool::local(12)) != spool_key(LinkedSpool::spoolman(12)));
    CHECK(spool_key(LinkedSpool{}) == 0);
}

TEST_CASE("a lane's filament identity written to its registry spool leaves the weights alone",
          "[spool-assign][local_spools]") {
    SpoolInfo record;
    record.id = 4;
    record.local_registry = true;
    record.material = "PLA";
    record.vendor = "Polymaker";
    record.filament_name = "PolyTerra";
    record.color_hex = "E63A2E";
    record.remaining_weight_g = 800;
    record.initial_weight_g = 1000;

    SlotInfo lane;
    lane.material = "PETG";
    lane.brand = "Prusament";
    lane.spool_name = "Azure";
    lane.color_rgb = 0x2E7BE6;
    lane.remaining_weight_g = 123;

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

    // The form's "Generic" is no maker, so a record without one stays without.
    SpoolInfo unbranded = record;
    unbranded.vendor.clear();
    lane.brand = "Generic";
    CHECK(spool_edited_by_lane(unbranded, lane).vendor.empty());
    CHECK(spool_edited_by_lane(record, lane).vendor == "Generic");
}

TEST_CASE("a spool added by hand carries the form's material, color and weights",
          "[spool-assign][local_spools]") {
    SlotInfo lane;
    lane.material = "PETG";
    lane.brand = "Prusament";
    lane.spool_name = "Azure";
    lane.color_rgb = 0x2E7BE6;
    lane.total_weight_g = 750;
    lane.remaining_weight_g = 300;

    SpoolInfo draft = spool_drafted_from_lane(lane);
    CHECK(draft.material == "PETG");
    CHECK(draft.vendor == "Prusament");
    CHECK(draft.filament_name == "Azure");
    CHECK(draft.color_hex == "2E7BE6");
    CHECK(draft.initial_weight_g == 750);
    CHECK(draft.remaining_weight_g == 300);

    // No stated weight is a full spool of the default size; "Generic" is no brand; a
    // remaining weight cannot exceed the full one.
    lane.total_weight_g = -1;
    lane.remaining_weight_g = -1;
    lane.brand = "Generic";
    draft = spool_drafted_from_lane(lane);
    CHECK(draft.initial_weight_g == kDefaultSpoolGrams);
    CHECK(draft.remaining_weight_g == kDefaultSpoolGrams);
    CHECK(draft.vendor.empty());
    lane.total_weight_g = 500;
    lane.remaining_weight_g = 900;
    CHECK(spool_drafted_from_lane(lane).remaining_weight_g == 500);

    // A lane with no declared color drafts none.
    lane.color_rgb = kAmsDefaultSlotColor;
    CHECK(spool_drafted_from_lane(lane).color_hex.empty());
}
