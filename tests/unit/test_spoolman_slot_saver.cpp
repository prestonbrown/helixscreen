// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "color_picker_model.h"
#include "lane_translation.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "printer_state.h"
#include "spoolman_catalog_search.h"
#include "spoolman_slot_saver.h"
#include "spoolman_types.h"

#include <functional>
#include <optional>
#include <set>

#include "../catch_amalgamated.hpp"

using namespace helix;

/// The server holds only spool 42, the spool make_test_slot() links.
static void serve_only_linked_spool(MoonrakerClientMock& client) {
    auto& spools = client.spoolman_mock().get_mock_spools();
    spools.clear();
    SpoolInfo linked;
    linked.id = 42;
    spools.push_back(linked);
}

static SlotInfo make_test_slot() {
    SlotInfo slot;
    slot.slot_index = 0;
    slot.spoolman_id = 42;
    slot.brand = "Polymaker";
    slot.material = "PLA";
    slot.color_rgb = 0xFF0000; // Red
    slot.color_name = "Red";
    slot.spoolman_filament_id = 100;
    slot.remaining_weight_g = 800.0f;
    slot.total_weight_g = 1000.0f;
    return slot;
}

/// A filament record named after its material, as a bare find-or-create call
/// would file it.
static NewFilament record(const char* material, const char* color_hex) {
    NewFilament f;
    f.material = material;
    f.precise_type = material;
    f.name = material;
    f.color_hex = color_hex;
    return f;
}

/// The mock printer and API every save() case talks to.
struct SaverApiFixture {
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api{client, state};
};

TEST_CASE("SpoolmanSlotSaver save: an incomplete or unchanged slot sends Spoolman nothing",
          "[spoolman][slot_saver][create]") {
    // Spoolman identifies a filament by vendor, material and color. One Save is
    // one outcome, so a refused save does not write the weight either, and a
    // catalog pick needs nothing from the server.
    using Intent = SpoolmanSlotSaver::LinkIntent;
    struct Row {
        const char* what;
        std::function<void(SlotInfo& original, SlotInfo& edited)> edit;
        Intent intent;
        bool success, no_brand, no_material, no_color;
    };
    const Row rows[] = {
        {"nothing changed", [](SlotInfo&, SlotInfo&) {}, Intent::UpdateLinked, true, false, false,
         false},
        {"a linked edit without a brand",
         [](SlotInfo&, SlotInfo& e) {
             e.brand = "";
             e.material = "PETG";
         },
         Intent::UpdateLinked, false, true, false, false},
        {"a missing brand holds back the weight too",
         [](SlotInfo&, SlotInfo& e) {
             e.brand = "";
             e.remaining_weight_g = 600.0f;
         },
         Intent::UpdateLinked, false, true, false, false},
        {"an unlinked slot without a material",
         [](SlotInfo& o, SlotInfo& e) {
             o.spoolman_id = e.spoolman_id = 0;
             e.material = "";
         },
         Intent::CreateAndRebind, false, false, true, false},
        {"a new spool on the no-color gray",
         [](SlotInfo&, SlotInfo& e) {
             e.brand = "Creality";
             e.color_rgb = kAmsDefaultSlotColor;
         },
         Intent::CreateAndRebind, false, false, false, true},
        {"a catalog pick on a linked slot Spoolman could not describe",
         [](SlotInfo& o, SlotInfo& e) {
             o.brand = e.brand = "";
             e.catalog_id = "sunlu-pla-plus-2-0";
             e.product_name = "PLA+ 2.0";
         },
         Intent::UpdateLinked, true, false, false, false},
    };
    for (const Row& r : rows) {
        CAPTURE(r.what);
        SaverApiFixture f;
        serve_only_linked_spool(f.client);
        SlotInfo original = make_test_slot();
        SlotInfo edited = original;
        r.edit(original, edited);

        SpoolmanSlotSaver saver(&f.api);
        std::optional<SaveResult> got;
        saver.save(original, edited, r.intent, [&](const SaveResult& res) { got = res; });

        REQUIRE(got);
        CHECK(got->success == r.success);
        CHECK(got->missing.brand == r.no_brand);
        CHECK(got->missing.material == r.no_material);
        CHECK(got->missing.color == r.no_color);
        CHECK_FALSE(got->repointed_filament);
        CHECK_FALSE(got->created_new_spool);
        const auto& mock = f.client.spoolman_mock();
        CHECK(mock.spool_updates.empty());
        CHECK(mock.weight_updates.empty());
        CHECK(mock.filament_updates.empty());
        CHECK(mock.created_vendors.empty());
        CHECK(mock.created_filaments.empty());
        CHECK(mock.created_spools.empty());
    }
}

// A save never edits a filament record other spools may share: it finds or
// creates the one the slot describes and points the spool at it.
TEST_CASE("SpoolmanSlotSaver save: a filament edit finds or creates a record and repoints",
          "[spoolman][slot_saver]") {
    struct Row {
        const char* what;
        std::function<void(SlotInfo& original, SlotInfo& edited)> edit;
        // A second record on the server, besides Polymaker's PLA Red (100).
        const char* other_vendor;
        const char* other_material;
        int vendor_id, filament_id;
        const char* created_vendor;   // "" when one is reused
        const char* created_material; // "" when a filament is reused
        const char* created_hex;
        float weight_g; // 0 when no weight is written
    };
    const Row rows[] = {
        {"another vendor's existing filament", [](SlotInfo&, SlotInfo& e) { e.brand = "eSUN"; },
         "eSUN", "PLA", 2, 200, "", "", "", 0},
        {"a new vendor and filament",
         [](SlotInfo&, SlotInfo& e) {
             e.brand = "UniqueTestBrand";
             e.material = "Nylon"; // Spoolman records the type the slicer knows it by
             e.color_rgb = 0x123456;
         },
         nullptr, nullptr, 50, 500, "UniqueTestBrand", "PA", "123456", 0},
        {"a new filament under the same vendor, and a weight",
         [](SlotInfo&, SlotInfo& e) {
             e.material = "ABS";
             e.remaining_weight_g = 500.0f;
         },
         nullptr, nullptr, 1, 500, "", "ABS", "FF0000", 500.0f},
        {"a spool that carried no filament id",
         [](SlotInfo& o, SlotInfo& e) {
             o.spoolman_filament_id = e.spoolman_filament_id = 0;
             e.material = "PETG";
         },
         nullptr, nullptr, 1, 500, "", "PETG", "FF0000", 0},
        {"an edit that resolves to the same record",
         [](SlotInfo&, SlotInfo& e) { e.brand = "polymaker"; }, nullptr, nullptr, 1, 100, "", "",
         "", 0},
        {"an existing filament, and a weight",
         [](SlotInfo&, SlotInfo& e) {
             e.material = "PETG";
             e.remaining_weight_g = 600.0f;
         },
         "Polymaker", "PETG", 1, 200, "", "", "", 600.0f},
    };
    for (const Row& r : rows) {
        CAPTURE(r.what);
        SaverApiFixture f;
        serve_only_linked_spool(f.client);
        auto& mock = f.client.spoolman_mock();
        mock.add_vendor(1, "Polymaker");
        mock.add_filament(100, 1, "PLA", "FF0000", "PLA Red");
        if (r.other_vendor) {
            const bool same_vendor = std::string(r.other_vendor) == "Polymaker";
            if (!same_vendor)
                mock.add_vendor(2, r.other_vendor);
            mock.add_filament(200, same_vendor ? 1 : 2, r.other_material, "FF0000",
                              std::string(r.other_material) + " Red");
        }
        mock.next_created_vendor_id = 50;
        mock.next_created_filament_id = 500;

        SlotInfo original = make_test_slot();
        SlotInfo edited = original;
        r.edit(original, edited);

        SpoolmanSlotSaver saver(&f.api);
        SaveResult got{};
        saver.save(original, edited, [&](const SaveResult& res) { got = res; });

        REQUIRE(got.success);
        CHECK(got.new_vendor_id == r.vendor_id);
        CHECK(got.new_filament_id == r.filament_id);
        CHECK(mock.filament_updates.empty());

        const bool repointed = r.filament_id != 100;
        CHECK(got.repointed_filament == repointed);
        REQUIRE(mock.spool_updates.size() == (repointed ? 1u : 0u));
        if (repointed) {
            CHECK(mock.spool_updates[0].spool_id == 42);
            CHECK(mock.spool_updates[0].patch["filament_id"] == r.filament_id);
        }

        REQUIRE(mock.created_vendors.size() == (*r.created_vendor ? 1u : 0u));
        if (*r.created_vendor)
            CHECK(mock.created_vendors[0]["name"] == r.created_vendor);

        REQUIRE(mock.created_filaments.size() == (*r.created_material ? 1u : 0u));
        if (*r.created_material) {
            const auto& posted = mock.created_filaments[0];
            CHECK(posted["vendor_id"] == r.vendor_id);
            CHECK(posted["material"] == r.created_material);
            CHECK(posted["color_hex"] == r.created_hex);
        }

        if (r.weight_g > 0) {
            CHECK(mock.get_mock_spools()[0].remaining_weight_g == Catch::Approx(r.weight_g));
        } else {
            CHECK(mock.weight_updates.empty());
        }
    }
}

TEST_CASE("SpoolmanSlotSaver is_filament_complete: a brand, a material and a chosen colour",
          "[spoolman][slot_saver]") {
    const auto slot = [](const char* brand, const char* material, uint32_t rgb) {
        SlotInfo s;
        s.brand = brand;
        s.material = material;
        s.color_rgb = rgb;
        return s;
    };
    CHECK(SpoolmanSlotSaver::is_filament_complete(slot("Polymaker", "PLA", 0xFF0000)));
    CHECK_FALSE(SpoolmanSlotSaver::is_filament_complete(slot("", "PLA", 0xFF0000)));
    CHECK_FALSE(SpoolmanSlotSaver::is_filament_complete(slot("Polymaker", "", 0xFF0000)));
    CHECK_FALSE(
        SpoolmanSlotSaver::is_filament_complete(slot("Polymaker", "PLA", kAmsDefaultSlotColor)));
}

// LinkIntent is explicit because a lane keeps its link across an eject: only the
// user knows whether the spool now in it is a different one.

TEST_CASE_METHOD(SaverApiFixture,
                 "SpoolmanSlotSaver CreateAndRebind creates even when a link exists",
                 "[spoolman][slot_saver][intent]") {
    SlotInfo original = make_test_slot(); // spoolman_id = 42
    SlotInfo edited = original;
    edited.brand = "Creality";
    edited.material = "PLA";
    edited.color_rgb = 0xE53935;

    SpoolmanSlotSaver saver(&api);
    bool done = false;
    SaveResult captured;
    saver.save(original, edited, SpoolmanSlotSaver::LinkIntent::CreateAndRebind,
               [&](const SaveResult& r) {
                   done = true;
                   captured = r;
               });

    REQUIRE(done);
    CHECK(captured.success);
    // A NEW spool must exist, and the previously linked one must be untouched.
    CHECK(captured.created_new_spool);
    CHECK(captured.new_spool_id != 0);
    CHECK(captured.new_spool_id != original.spoolman_id);
    for (const auto& rec : client.spoolman_mock().spool_updates) {
        CHECK(rec.spool_id != original.spoolman_id);
    }
}

TEST_CASE_METHOD(SaverApiFixture, "SpoolmanSlotSaver UnlinkLocalOnly writes nothing to Spoolman",
                 "[spoolman][slot_saver][intent]") {
    SlotInfo original = make_test_slot();
    SlotInfo edited = original;
    edited.material = "PETG";
    edited.remaining_weight_g = 111.0f;

    SpoolmanSlotSaver saver(&api);
    bool done = false;
    saver.save(original, edited, SpoolmanSlotSaver::LinkIntent::UnlinkLocalOnly,
               [&](const SaveResult& r) {
                   done = true;
                   CHECK(r.success);
               });

    REQUIRE(done);
    CHECK(client.spoolman_mock().spool_updates.empty());
    CHECK(client.spoolman_mock().weight_updates.empty());
}

TEST_CASE("build_spool_patches: a spool weight edit reaches the spool the display reads",
          "[spoolman][slot_saver]") {
    // Spoolman copies the filament's spool_weight onto a spool when it is
    // created and serves the spool's own value from then on, which is what
    // the edit modal shows.
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);

    std::optional<SpoolInfo> original;
    api.spoolman().get_spoolman_spool(
        1, [&](const std::optional<SpoolInfo>& s) { original = s; }, nullptr);
    REQUIRE(original.has_value());
    SpoolInfo edited = *original;
    edited.spool_weight_g = original->spool_weight_g + 55.0;

    nlohmann::json spool_patch;
    nlohmann::json filament_patch;
    SpoolmanSlotSaver::build_spool_patches(*original, edited, spool_patch, filament_patch);
    if (!spool_patch.empty()) {
        api.spoolman().update_spoolman_spool(edited.id, spool_patch, nullptr, nullptr);
    }
    if (!filament_patch.empty()) {
        api.spoolman().update_spoolman_filament(edited.filament_id, filament_patch, nullptr,
                                                nullptr);
    }

    std::optional<SpoolInfo> reread;
    api.spoolman().get_spoolman_spool(
        1, [&](const std::optional<SpoolInfo>& s) { reread = s; }, nullptr);
    REQUIRE(reread.has_value());
    CHECK(reread->spool_weight_g == Catch::Approx(edited.spool_weight_g));
}

// The Orca preset id names one filament, so it goes when the spool lands on another.
TEST_CASE("SpoolmanSlotSaver apply_save_result_identity: which ids a save result carries over",
          "[spoolman][slot_saver][local_spools]") {
    struct Row {
        const char* what;
        bool registry_link;
        bool created, repointed;
        int spool, filament, vendor; // what the result carries
        int want_spool, want_filament, want_vendor;
        const char* want_orca;
    };
    const Row rows[] = {
        {"repoint to another filament", false, false, true, 0, 200, 8, 42, 200, 8, ""},
        {"repoint to the same filament", false, false, true, 0, 100, 0, 42, 100, 7, "GFL99"},
        {"a new spool on a new filament", false, true, false, 99, 300, 0, 99, 300, 7, ""},
        // A registry link holds no Spoolman filament or vendor to keep.
        {"a new spool replaces a registry link", true, true, false, 99, 0, 0, 99, 0, 0, "GFL99"},
        {"neither created nor repointed", false, false, false, 99, 300, 9, 42, 100, 7, "GFL99"},
    };
    for (const Row& r : rows) {
        CAPTURE(r.what);
        SlotInfo committed = make_test_slot();
        committed.spoolman_vendor_id = 7;
        committed.spoolman_orca_filament_id = "GFL99";
        if (r.registry_link)
            helix::set_spool_link(committed, helix::LinkedSpool::local(7));
        SaveResult result;
        result.success = true;
        result.created_new_spool = r.created;
        result.repointed_filament = r.repointed;
        result.new_spool_id = r.spool;
        result.new_filament_id = r.filament;
        result.new_vendor_id = r.vendor;

        SpoolmanSlotSaver::apply_save_result_identity(committed, result);

        CHECK(committed.spoolman_id == r.want_spool);
        CHECK(committed.local_spool_id == 0);
        CHECK(committed.spoolman_filament_id == r.want_filament);
        CHECK(committed.spoolman_vendor_id == r.want_vendor);
        CHECK(committed.spoolman_orca_filament_id == r.want_orca);
    }
}

// The filament record a new spool files under

TEST_CASE_METHOD(SaverApiFixture,
                 "SpoolmanSlotSaver save: reuse, a repoint and a catalog pick through the API",
                 "[spoolman][slot_saver][exact_filament]") {
    serve_only_linked_spool(client);
    client.spoolman_mock().add_vendor(1, "Polymaker");
    client.spoolman_mock().add_filament(100, 1, "PLA", "7A7A7A", "Stone Grey");
    client.spoolman_mock().add_filament(8, 1, "PLA", "7A7A7A", "Silk PLA Grey");
    client.spoolman_mock().next_created_filament_id = 501;
    SpoolmanSlotSaver saver(&api);

    SlotInfo original = make_test_slot();
    original.material = "PLA";
    original.color_rgb = 0x7A7A7A;
    original.color_name = "Grey";
    original.spoolman_filament_id = 100;
    SlotInfo edited = original;
    SaveResult got{};

    SECTION("a linked spool moved to the type of an exact record is repointed to it") {
        edited.material = "Silk PLA";
        saver.save(original, edited, [&](const SaveResult& res) { got = res; });
        REQUIRE(got.success);
        CHECK(got.repointed_filament);
        CHECK(got.new_filament_id == 8);
        CHECK(client.spoolman_mock().created_filaments.empty());
    }
    SECTION("a linked spool moved to a type with no exact record files a new one, however near "
            "another is") {
        edited.material = "PLA+";
        edited.nozzle_temp_min = 200;
        edited.nozzle_temp_max = 230;
        edited.bed_temp = 60;
        saver.save(original, edited, [&](const SaveResult& res) { got = res; });
        REQUIRE(got.success);
        CHECK(got.repointed_filament);
        CHECK(got.new_filament_id == 501);
        REQUIRE(client.spoolman_mock().created_filaments.size() == 1);
        const auto& payload = client.spoolman_mock().created_filaments[0];
        CHECK(payload["material"] == "PLA");
        CHECK(payload["name"] == "PLA+ Grey");
        CHECK(payload["settings_extruder_temp"] == 215);
        CHECK(payload["settings_bed_temp"] == 60);
    }
    SECTION("a chosen filament record is used as it is, with no lookup or create") {
        saver.set_chosen_filament_id(8);
        edited.material = "PLA+";
        saver.save(original, edited, [&](const SaveResult& res) { got = res; });
        REQUIRE(got.success);
        CHECK(got.repointed_filament);
        CHECK(got.new_filament_id == 8);
        CHECK(client.spoolman_mock().created_filaments.empty());
    }
    SECTION("a catalog pick alone does no filament work") {
        edited.catalog_id = "polymaker-polyterra-pla";
        edited.product_name = "PolyTerra PLA";
        saver.save(original, edited, [&](const SaveResult& res) { got = res; });
        REQUIRE(got.success);
        CHECK_FALSE(got.repointed_filament);
        CHECK(client.spoolman_mock().created_filaments.empty());
        CHECK(client.spoolman_mock().spool_updates.empty());
    }
}

TEST_CASE_METHOD(SaverApiFixture, "SpoolmanSlotSaver: a color that is not hex reports an error",
                 "[spoolman][slot_saver][filament]") {
    SpoolmanSlotSaver saver(&api);
    bool failed = false;
    saver.find_or_create_filament(
        7, record("PLA", "XYZ"), [](int) {}, [&](const MoonrakerError&) { failed = true; });
    CHECK(failed);
    CHECK(client.spoolman_mock().created_filaments.empty());
}

TEST_CASE("SpoolmanSlotSaver::find_unheld_spool offers a spool no lane holds",
          "[spoolman][slot_saver][spool_match]") {
    const auto spool = [](int id, double left) {
        SpoolInfo s;
        s.id = id;
        s.filament_id = 10;
        s.vendor = "Polymaker";
        s.material = "PETG";
        s.filament_name = "PolyLite PETG Clear";
        s.color_hex = "#FFFFFF80";
        s.initial_weight_g = 1000;
        s.remaining_weight_g = left;
        return s;
    };
    NewFilament wanted;
    wanted.material = "PETG";
    wanted.name = "polylite  PETG clear";
    wanted.color_hex = "FFFFFF80";
    const auto offered = [&](const std::vector<SpoolInfo>& spools, std::set<int> held = {},
                             int chosen = 0, const std::string& brand = "polymaker") {
        const SpoolInfo* found =
            SpoolmanSlotSaver::find_unheld_spool(spools, held, brand, wanted, chosen);
        return found ? found->id : 0;
    };

    SECTION("a matching spool nobody holds is offered") {
        CHECK(offered({spool(156, 1000)}) == 156);
    }
    SECTION("a spool a lane holds is not") {
        CHECK(offered({spool(156, 1000)}, {156}) == 0);
        CHECK(offered({spool(156, 1000), spool(157, 1000)}, {156}) == 157);
    }
    SECTION("an archived spool is not") {
        SpoolInfo away = spool(156, 1000);
        away.archived = true;
        CHECK(offered({away}) == 0);
    }
    SECTION("an empty spool is not, one of unknown weight is") {
        CHECK(offered({spool(156, 0)}) == 0);
        CHECK(offered({spool(156, SpoolInfo::kRemainingUnknown)}) == 156);
    }
    SECTION("another color, product or brand is not") {
        SpoolInfo other = spool(156, 1000);
        other.color_hex = "#000000";
        CHECK(offered({other}) == 0);
        other = spool(156, 1000);
        other.filament_name = "PolyLite PETG Black";
        CHECK(offered({other}) == 0);
        CHECK(offered({spool(156, 1000)}, {}, 0, "eSUN") == 0);
    }
    SECTION("the least left is taken, so a partly used spool goes before a full one") {
        CHECK(offered({spool(1, 1000), spool(2, 620), spool(3, 620)}) == 2);
        CHECK(offered({spool(1, SpoolInfo::kRemainingUnknown), spool(2, 900)}) == 2);
    }
    SECTION("a chosen record matches by id and ignores the typed name and color") {
        SpoolInfo other = spool(156, 1000);
        other.filament_id = 77;
        other.color_hex = "#123456";
        CHECK(offered({other}, {}, 77) == 156);
        CHECK(offered({other}, {}, 10) == 0);
    }
}
