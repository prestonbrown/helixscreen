// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_dryer_spool_menu.h"
#include "ui_unit_art.h"

#include "../lvgl_test_fixture.h"
#include "dryer_spool_positions.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "standalone_dryer_providers.h"

#include <map>
#include <memory>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::standalone_dryer;
using json = nlohmann::json;
using Kind = SpoolPosition::Kind;

namespace {

/// Keeps one database value per key and answers an absent key the way Moonraker does.
class DatabaseAPI : public MoonrakerAPI {
  public:
    using MoonrakerAPI::MoonrakerAPI;
    void database_get_item(const std::string& ns, const std::string& key,
                           helix::SharedCallback<void(const json&)> on_success,
                           ErrorCallback on_error) override {
        const auto it = stored.find(ns + "/" + key);
        if (it == stored.end()) {
            MoonrakerError err;
            err.type = MoonrakerErrorType::JSON_RPC_ERROR;
            err.code = 404;
            err.message = "Key not found";
            if (on_error) {
                on_error(err);
            }
            return;
        }
        on_success(it->second);
    }
    void database_post_item(const std::string& ns, const std::string& key, const json& value,
                            helix::SharedCallback<void()> on_success, ErrorCallback) override {
        stored[ns + "/" + key] = value;
        if (on_success) {
            on_success();
        }
    }
    std::map<std::string, json> stored;
};

SlotInfo spool(uint32_t rgb, const char* material, int spoolman_id = 0) {
    SlotInfo s;
    s.status = SlotStatus::AVAILABLE;
    s.color_rgb = rgb;
    s.material = material;
    s.brand = "Polymaker";
    s.spoolman_id = spoolman_id;
    return s;
}

SpoolPosition linked(int lane) {
    SpoolPosition p;
    p.kind = Kind::Lane;
    p.lane = lane;
    return p;
}

SpoolPosition own(const SlotInfo& s) {
    SpoolPosition p;
    p.kind = Kind::Spool;
    p.spool = s;
    return p;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "dryer places saved to the database read back the same, per dryer",
                 "[dryer_spools][persistence]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    DatabaseAPI api(client, state);

    const SpoolPositions saved = {linked(2), own(spool(0xD02020, "PETG", 15)), {}, linked(0)};
    bool saved_ok = false;
    save_positions(api, "ff_vds", saved, [&](bool ok) { saved_ok = ok; });
    REQUIRE(saved_ok);
    REQUIRE(api.stored.size() == 1);

    std::optional<SpoolPositions> read;
    load_positions(api, "ff_vds", 4, [&](SpoolPositions p) { read = std::move(p); });
    REQUIRE(read.has_value());
    REQUIRE(read->size() == 4);
    CHECK((*read)[0].kind == Kind::Lane);
    CHECK((*read)[0].lane == 2);
    REQUIRE((*read)[1].kind == Kind::Spool);
    CHECK((*read)[1].spool.color_rgb == 0xD02020u);
    CHECK((*read)[1].spool.material == "PETG");
    CHECK((*read)[1].spool.brand == "Polymaker");
    CHECK((*read)[1].spool.spoolman_id == 15);
    CHECK((*read)[2].kind == Kind::Unassigned);
    CHECK((*read)[3].kind == Kind::Lane);
    CHECK((*read)[3].lane == 0);

    // Another dryer on the same printer has nothing assigned yet.
    std::optional<SpoolPositions> other;
    load_positions(api, "other_dryer", 2, [&](SpoolPositions p) { other = std::move(p); });
    REQUIRE(other.has_value());
    REQUIRE(other->size() == 2);
    CHECK_FALSE(any_assigned(*other));
}

TEST_CASE_METHOD(LVGLTestFixture, "a dryer id with path characters is one database key of its own",
                 "[dryer_spools][persistence]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    DatabaseAPI api(client, state);

    // Moonraker reads "." in a key as a path into the value; "/" is no key character either.
    const std::string ids[] = {"native/ff_vds", "native.ff_vds", "native_ff_vds"};
    for (int i = 0; i < 3; ++i) {
        save_positions(api, ids[i], {linked(i)}, nullptr);
    }
    REQUIRE(api.stored.size() == 3);
    const std::string prefix = std::string(kSpoolPositionsNamespace) + "/";
    for (const auto& [key, value] : api.stored) {
        const std::string segment = key.substr(prefix.size());
        CHECK(segment.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
                                        "0123456789_-") == std::string::npos);
    }
    for (int i = 0; i < 3; ++i) {
        std::optional<SpoolPositions> read;
        load_positions(api, ids[i], 1, [&](SpoolPositions p) { read = std::move(p); });
        REQUIRE(read.has_value());
        CHECK((*read)[0].lane == i);
    }
}

TEST_CASE("a damaged or foreign dryer record reads as unassigned places", "[dryer_spools]") {
    // Any client can write the database.
    const json value = {
        {"positions", json::array({{{"lane", -1}}, "x", {{"spool", 3}}, nullptr, {{"lane", 1}}})}};
    const SpoolPositions read = positions_from_json(value, 4);
    REQUIRE(read.size() == 4);
    CHECK(read[0].kind == Kind::Unassigned);
    CHECK(read[1].kind == Kind::Unassigned);
    CHECK(read[2].kind == Kind::Unassigned);
    CHECK(read[3].kind == Kind::Unassigned);
    CHECK(positions_from_json(json::object(), 2).size() == 2);
    CHECK_FALSE(any_assigned(positions_from_json(json("nonsense"), 2)));
}

TEST_CASE("a place linked to a lane shows what the lane holds now", "[dryer_spools][link]") {
    std::map<int, SlotInfo> lanes = {{1, spool(0x2060E0, "PLA")}};
    const LaneReader read = [&lanes](int lane) -> std::optional<SlotInfo> {
        const auto it = lanes.find(lane);
        return it == lanes.end() ? std::nullopt : std::optional<SlotInfo>(it->second);
    };
    const SpoolPositions places = {linked(1), {}};

    auto shown = position_spool(places[0], read);
    REQUIRE(shown.has_value());
    CHECK(shown->color_rgb == 0x2060E0u);

    // The user swaps the lane's spool: the place follows without being told.
    lanes[1] = spool(0x30A040, "PETG");
    shown = position_spool(places[0], read);
    REQUIRE(shown.has_value());
    CHECK(shown->color_rgb == 0x30A040u);
    CHECK(shown->material == "PETG");
    std::vector<helix::ui::UnitArtLane> drawn = helix::ui::dryer_drawn_lanes(places, 2, read);
    REQUIRE(drawn.size() == 2);
    CHECK(drawn[0].filled);
    CHECK(drawn[0].color == 0x30A040u);

    // A lane the filament system no longer has shows nothing.
    lanes.clear();
    CHECK_FALSE(position_spool(places[0], read).has_value());
    drawn = helix::ui::dryer_drawn_lanes(places, 2, read);
    REQUIRE(drawn.size() == 2);
    CHECK_FALSE(drawn[0].filled);
}

TEST_CASE("unassigned places keep stand-ins only until any place is assigned",
          "[dryer_spools][bare_reel]") {
    const LaneReader no_lanes = [](int) { return std::optional<SlotInfo>(); };
    SpoolPositions places(4);
    CHECK(helix::ui::dryer_drawn_lanes(places, 4, no_lanes).empty());

    places[2] = own(spool(0xE0C020, "ABS"));
    const auto drawn = helix::ui::dryer_drawn_lanes(places, 4, no_lanes);
    REQUIRE(drawn.size() == 4);
    CHECK_FALSE(drawn[0].filled);
    CHECK_FALSE(drawn[1].filled);
    CHECK(drawn[2].filled);
    CHECK(drawn[2].color == 0xE0C020u);
    CHECK_FALSE(drawn[3].filled);
}

TEST_CASE("a dryer's places split evenly across its zones", "[dryer_spools]") {
    CHECK(zone_places(0, 2, 4).first == 0);
    CHECK(zone_places(0, 2, 4).count == 2);
    CHECK(zone_places(1, 2, 4).first == 2);
    CHECK(zone_places(1, 2, 4).count == 2);
    CHECK(zone_places(2, 2, 4).count == 0);
    CHECK(zone_places(0, 3, 4).count == 0);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "unit art widget: a standalone dryer draws assigned spools and bare reels",
                 "[dryer_spools][bare_reel][unit-art]") {
    PrinterDiscovery hw;
    hw.set_printer_objects({"toolhead", "ff_vds"});
    const auto dryers = native_dryers(hw);
    REQUIRE(dryers.size() == 1);
    const std::string drawing = dryers[0].drawing;
    REQUIRE(helix::ui::unit_art_drawing_bays(drawing) == 4);

    lv_obj_t* art = helix::ui::unit_art_create(test_screen(), helix::ui::UnitArtTier::Full);
    lv_obj_set_size(art, 320, 240);
    SpoolPositions places(4);
    places[0] = own(spool(0xD02020, "PLA"));
    const LaneReader no_lanes = [](int) { return std::optional<SlotInfo>(); };
    helix::ui::unit_art_set_drawing(art, drawing,
                                    helix::ui::dryer_drawn_lanes(places, 4, no_lanes));
    lv_obj_t* first = helix::ui::unit_art_lane_color_obj(art, 0);
    REQUIRE(first != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(first));
    CHECK(lv_color_eq(lv_obj_get_style_image_recolor(first, LV_PART_MAIN), lv_color_hex(0xD02020)));
    CHECK(lv_obj_is_hidden(helix::ui::unit_art_lane_color_obj(art, 1)));
    CHECK(lv_obj_is_hidden(helix::ui::unit_art_lane_color_obj(art, 3)));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a tap picks a dryer spool only where the spool shows a touch target wide",
                 "[dryer_spools][tap]") {
    PrinterDiscovery hw;
    hw.set_printer_objects({"toolhead", "ff_vds"});
    const std::string drawing = native_dryers(hw)[0].drawing;
    lv_obj_t* art = helix::ui::unit_art_create(test_screen(), helix::ui::UnitArtTier::Full);
    constexpr int32_t kTarget = 44;

    // The middle of the strip of spool 1 left showing in front of spool 2.
    auto strip_middle = [art]() {
        lv_area_t one;
        lv_area_t two;
        lv_point_t outlet;
        REQUIRE(helix::ui::unit_art_lane_place(art, 1, one, outlet));
        REQUIRE(helix::ui::unit_art_lane_place(art, 2, two, outlet));
        lv_area_t coords;
        lv_obj_get_coords(art, &coords);
        return lv_point_t{coords.x1 + (one.x1 + two.x1) / 2, coords.y1 + (one.y1 + one.y2) / 2};
    };

    lv_obj_set_size(art, 900, 700);
    helix::ui::unit_art_set_drawing(art, drawing);
    lv_obj_update_layout(art);
    lv_point_t p = strip_middle();
    CHECK(helix::ui::dryer_spool_at(art, p, 0, 2, kTarget) == 1);
    // The other chamber's places are not there.
    CHECK(helix::ui::dryer_spool_at(art, p, 2, 2, kTarget) == -1);

    // Drawn small, the strip is too narrow to aim at.
    lv_obj_set_size(art, 240, 190);
    helix::ui::unit_art_set_drawing(art, drawing);
    lv_obj_update_layout(art);
    p = strip_middle();
    CHECK(helix::ui::dryer_spool_at(art, p, 0, 2, kTarget) == -1);
}

TEST_CASE_METHOD(LVGLTestFixture, "Undo of a spool chosen for a lane-linked place links it again",
                 "[dryer_spools][link]") {
    helix::ui::DryerSpoolPlaces places;
    places.open("ff_vds", 4, nullptr);
    places.set_place(0, linked(1));

    helix::ui::AmsEditOverlay::SpoolTarget target = places.editor_target(0, "Chamber A · Left");
    target.commit(spool(0xD02020, "PETG"));
    REQUIRE(places.positions()[0].kind == Kind::Spool);

    // Not a copy of what the lane held when the spool was chosen: the link itself.
    target.undo();
    CHECK(places.positions()[0].kind == Kind::Lane);
    CHECK(places.positions()[0].lane == 1);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "A registry spool with no material still fills the place it is put in",
                 "[dryer_spools][local_spools]") {
    helix::ui::DryerSpoolPlaces places;
    places.open("ff_vds", 4, nullptr);

    helix::ui::AmsEditOverlay::SpoolTarget target = places.editor_target(0, "Chamber A · Left");
    SlotInfo registry;
    helix::set_spool_link(registry, helix::LinkedSpool::local(5));
    REQUIRE(registry.material.empty());
    CHECK(target.commit(registry));
    REQUIRE(places.positions()[0].kind == Kind::Spool);
    CHECK(places.positions()[0].spool.local_spool_id == 5);

    // A pick naming no spool and no material empties the place.
    target.commit(SlotInfo{});
    CHECK(places.positions()[0].kind != Kind::Spool);
}

TEST_CASE_METHOD(LVGLTestFixture, "a spool for a place that is gone is not reported as put there",
                 "[dryer_spools][live_save]") {
    auto places = std::make_unique<helix::ui::DryerSpoolPlaces>();
    places->open("ff_vds", 4, nullptr);
    const helix::ui::AmsEditOverlay::SpoolTarget target =
        places->editor_target(0, "Chamber A · Left");
    SECTION("another dryer is shown") {
        places->open("other", 4, nullptr);
    }
    SECTION("the dryer's screen closed") {
        places.reset();
    }
    CHECK_FALSE(target.commit(spool(0xD02020, "PETG")));
}
