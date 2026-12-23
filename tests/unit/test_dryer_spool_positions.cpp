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
