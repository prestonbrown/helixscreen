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

    // A multi-color spool matches by its first color.
    SpoolInfo rainbow = spool(9, "Polymaker", "PLA", "Rainbow", "");
    rainbow.multi_color_hexes = "#FF0000,#00FF00,#0000FF";
    q.color = 0xFF0000;
    CHECK(match_spool(q, rainbow).kind == MatchKind::Exact);
    q.color = 0x0000FF;
    CHECK(match_spool(q, rainbow).kind == MatchKind::None);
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

TEST_CASE("a lane with a spool opens to Edit, an empty one to Assign", "[spool-assign]") {
    struct Row {
        const char* name;
        const char* material;
        LinkedSpool link;
        SlotStatus status;
        LaneScreen screen;
    };
    const Row rows[] = {
        {"nothing known", "", {}, SlotStatus::UNKNOWN, LaneScreen::Assign},
        {"a material", "PETG", {}, SlotStatus::UNKNOWN, LaneScreen::Edit},
        {"a Spoolman spool", "", LinkedSpool::spoolman(12), SlotStatus::UNKNOWN, LaneScreen::Edit},
        {"a registry spool", "", LinkedSpool::local(12), SlotStatus::UNKNOWN, LaneScreen::Edit},
        {"ran out", "PETG", LinkedSpool::spoolman(12), SlotStatus::EMPTY, LaneScreen::Assign},
        {"tagless: filament, nothing recorded", "", {}, SlotStatus::AVAILABLE, LaneScreen::Edit},
        {"empty and unrecorded", "", {}, SlotStatus::EMPTY, LaneScreen::Assign},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        SlotInfo lane;
        lane.material = r.material;
        helix::set_spool_link(lane, r.link);
        lane.status = r.status;
        CHECK(screen_for_lane(lane) == r.screen);
    }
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

TEST_CASE("what a lane history entry holds", "[spool-assign][history]") {
    helix::lane_spool_history::Entry stored;
    stored.material = "ASA";
    stored.total_weight_g = 1000;
    // Shown as a row it states no remaining weight.
    const SpoolInfo row = helix::lane_spool_history::as_spool(stored);
    CHECK_FALSE(row.remaining_known());
    CHECK(row.initial_weight_g == Catch::Approx(1000));

    // Only a lane holding a material is recorded; "Generic" is no brand.
    SlotInfo lane;
    CHECK_FALSE(helix::lane_spool_history::entry_from_slot(lane).has_value());
    lane.material = "ASA";
    lane.brand = "Generic";
    lane.color_rgb = 0x7F7F7F;
    const auto entry = helix::lane_spool_history::entry_from_slot(lane);
    REQUIRE(entry.has_value());
    CHECK(entry->brand.empty());
    CHECK(entry->color_rgb == 0x7F7F7F);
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
    struct Row {
        const char* changed;
        void (*change)(SlotInfo&);
        bool undo;  // the lane changed this way can still be undone
        bool saved; // a save that changed only this leaves something to undo
    };
    const Row rows[] = {
        // notes, price, location and lot leave the lane as it was
        {"nothing", [](SlotInfo&) {}, true, false},
        // printing used some: still the same spool
        {"weight", [](SlotInfo& s) { s.remaining_weight_g = 550; }, true, true},
        {"spool", [](SlotInfo& s) { s.spoolman_id = 8; }, false, true},
        {"color", [](SlotInfo& s) { s.color_rgb = 0x123456; }, false, true},
        {"material", [](SlotInfo& s) { s.material = "PETG"; }, false, true},
        {"product", [](SlotInfo& s) { s.product_name = "PLA+ 2.0"; }, true, true},
    };
    SlotInfo after;
    after.spoolman_id = 7;
    after.material = "PLA";
    after.brand = "eSUN";
    after.color_rgb = 0xFFFFFF;
    after.remaining_weight_g = 600;
    after.total_weight_g = 1000;
    for (const Row& r : rows) {
        INFO(r.changed);
        SlotInfo changed = after;
        r.change(changed);
        CHECK(undo_still_applies(changed, after) == r.undo);
        CHECK(save_changed_lane(after, changed) == r.saved);
    }

    SlotInfo registry = after;
    helix::set_spool_link(registry, helix::LinkedSpool::local(5));
    SlotInfo other_registry = after;
    helix::set_spool_link(other_registry, helix::LinkedSpool::local(6));
    CHECK(undo_still_applies(registry, registry));
    CHECK_FALSE(undo_still_applies(other_registry, registry));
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

TEST_CASE("a spool tile names its vendor once", "[spool-assign][favorites]") {
    CHECK(spool_tile_label("Generic", "PLA") == "Generic PLA");
    CHECK(spool_tile_label("Creality", "CR-PETG") == "Creality CR-PETG");
    CHECK(spool_tile_label("Bambu Lab", "Bambu ASA") == "Bambu ASA");
    CHECK(spool_tile_label("Polymaker", "Polymaker PolyLite") == "Polymaker PolyLite");
    CHECK(spool_tile_label("", "PLA") == "PLA");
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

TEST_CASE("a spool of either tracker is named by a key that never meets the other's",
          "[spool-assign][local_spools]") {
    CHECK(spool_key(LinkedSpool::spoolman(12)) == 12);
    CHECK(spool_key(LinkedSpool::local(12)) == -12);
    CHECK(spool_key(LinkedSpool::local(12)) != spool_key(LinkedSpool::spoolman(12)));
    CHECK(spool_key(LinkedSpool{}) == 0);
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
