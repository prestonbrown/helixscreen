// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_search_debounce.h"
#include "ui_spool_wizard.h"

#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_variants.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "moonraker_error.h"
#include "printer_state.h"
#include "spoolman_catalog_search.h"
#include "spoolman_slot_saver.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ExternalFilament;
using helix::SpoolmanCatalogSearch;
using Availability = helix::SpoolmanCatalogSearch::Availability;

// The spool wizard's SpoolmanDB search: the catalog-to-filament mapping, vendor
// and filament reuse, and the wizard's handling of late or missing answers.

namespace {

ExternalFilament catalog_filament() {
    ExternalFilament f;
    f.id = "polymaker_petg_polylitepetgblue_1000_175_n";
    f.manufacturer = "Polymaker";
    f.name = "PolyLite PETG Blue";
    f.material = "PETG";
    f.color_hex = "1E5AA8";
    f.density = 1.25f;
    f.diameter = 1.75f;
    f.weight = 1000.0f;
    f.spool_weight = 140.0f;
    f.extruder_temp = 240;
    f.bed_temp = 75;
    return f;
}

/// A wizard wired to the mock API the way the app wires it.
struct WizardCatalogFixture : LVGLTestFixture {
    helix::PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api{client, state};
    SpoolWizardOverlay wizard;

    WizardCatalogFixture() {
        SpoolmanCatalogSearch::reset_cache();
        set_moonraker_api(&api);
    }
    ~WizardCatalogFixture() override {
        helix::ui::UpdateQueue::instance().drain();
        set_moonraker_api(nullptr);
        SpoolmanCatalogSearch::reset_cache();
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE("entry_from_catalog pre-fills everything Spoolman's create path takes",
          "[spool_wizard][spoolman_db]") {
    SECTION("a single-colour filament") {
        const auto e = SpoolWizardOverlay::entry_from_catalog(catalog_filament());
        CHECK(e.multi_color_hexes.empty());
        CHECK(e.nozzle_temp_min == 240);
        CHECK(e.nozzle_temp_max == 240);
        CHECK(e.bed_temp_min == 75);
        CHECK(e.bed_temp_max == 75);
        CHECK(e.server_id == -1);

        const auto payload = SpoolWizardOverlay::filament_create_payload(e, 3);
        CHECK(payload["color_hex"] == "1E5AA8");
        CHECK(payload["settings_extruder_temp"] == 240);
        CHECK(payload["settings_bed_temp"] == 75);
        CHECK(payload["spool_weight"] == Catch::Approx(140.0));
    }

    SECTION("a multi-colour filament goes in Spoolman's multi_color_hexes") {
        ExternalFilament f = catalog_filament();
        f.color_hex.clear();
        f.color_hexes = {"E53935", "FFEB3B"};
        f.multi_color_direction = "coaxial";
        const auto e = SpoolWizardOverlay::entry_from_catalog(f);
        CHECK(e.color_hex == "E53935");
        CHECK(e.multi_color_hexes == "E53935,FFEB3B");

        const auto payload = SpoolWizardOverlay::filament_create_payload(e, 3);
        CHECK(payload["multi_color_hexes"] == "E53935,FFEB3B");
        CHECK(payload["multi_color_direction"] == "coaxial");
        CHECK_FALSE(payload.contains("color_hex"));
    }

    SECTION("an unknown diameter is the common 1.75 mm") {
        ExternalFilament f = catalog_filament();
        f.diameter = 0;
        CHECK(SpoolWizardOverlay::entry_from_catalog(f).diameter == Catch::Approx(1.75));
    }
}

TEST_CASE_METHOD(WizardCatalogFixture,
                 "searches never stack: one in flight, the latest waiting, the superseded answer "
                 "dropped",
                 "[spool_wizard][spoolman_db]") {
    // The first query's answer is held back while three more are typed.
    client.defer_next("server.spoolman.proxy");
    const int before = client.call_count("server.spoolman.proxy");
    wizard.run_catalog_search("poly");
    wizard.run_catalog_search("esun");
    wizard.run_catalog_search("sunlu");
    wizard.run_catalog_search("prusament");
    drain();
    CHECK(client.call_count("server.spoolman.proxy") == before + 1);
    CHECK(wizard.catalog_results().empty());
    CHECK(wizard.catalog_state() == SpoolWizardOverlay::CatalogState::Loading);

    // The held answer lands: it is dropped, and only the latest query goes.
    client.fire_deferred("server.spoolman.proxy");
    drain();
    drain();
    CHECK(client.call_count("server.spoolman.proxy") == before + 2);
    REQUIRE_FALSE(wizard.catalog_results().empty());
    for (const auto& f : wizard.catalog_results()) {
        CHECK(f.manufacturer == "Prusament");
    }
    CHECK(wizard.catalog_state() == SpoolWizardOverlay::CatalogState::Results);
}

TEST_CASE_METHOD(WizardCatalogFixture,
                 "a catalog search that cannot answer: short query, failure, older Spoolman",
                 "[spool_wizard][spoolman_db]") {
    const int before = client.spoolman_mock().external_search_count();
    wizard.run_catalog_search("p");
    drain();
    CHECK(client.spoolman_mock().external_search_count() == before);
    CHECK(wizard.catalog_state() == SpoolWizardOverlay::CatalogState::Idle);

    client.fail_next("server.spoolman.proxy", MoonrakerError::unknown("timeout"));
    wizard.run_catalog_search("poly");
    drain();
    CHECK(wizard.catalog_state() == SpoolWizardOverlay::CatalogState::Error);

    client.spoolman_mock().set_external_search_supported(false);
    wizard.run_catalog_search("poly");
    drain();
    CHECK(SpoolmanCatalogSearch::availability(client.connection_generation()) ==
          SpoolmanCatalogSearch::Availability::Unavailable);
    // Hidden, not an error: the server simply has no catalog search.
    CHECK(wizard.catalog_state() == SpoolWizardOverlay::CatalogState::Idle);

    // One request per connection finds that out.
    const int asked = client.call_count("server.spoolman.proxy");
    wizard.run_catalog_search("prusa");
    drain();
    CHECK(client.call_count("server.spoolman.proxy") == asked);
}

TEST_CASE_METHOD(WizardCatalogFixture,
                 "a SpoolmanDB pick reuses the server's record of that filament and no other",
                 "[spool_wizard][spoolman_db]") {
    struct Row {
        const char* stored_material;
        const char* stored_color;
        const char* stored_name;
        const char* picked_material;
        const char* picked_name;
        int reused; // -1: none
    };
    const Row row = GENERATE(values<Row>({
        {"PETG", "1e5aa8", " polylite petg blue", "PETG", "PolyLite PETG Blue", 70},
        // A PLA+ pick is filed as the slicer's PLA, so its record carries PLA.
        {"PLA", "1E5AA8", "PolyLite PLA+ Blue", "PLA+", "PolyLite PLA+ Blue", 70},
        // Same vendor, material and color, but another product line.
        {"PETG", "1E5AA8", "PolyMax PETG Blue", "PETG", "PolyLite PETG Blue", -1},
    }));
    CAPTURE(row.stored_name, row.picked_name);
    client.spoolman_mock().add_vendor(7, "Polymaker");
    client.spoolman_mock().add_filament(70, 7, row.stored_material, row.stored_color,
                                        row.stored_name);
    wizard.load_vendors();
    drain();

    ExternalFilament f = catalog_filament();
    f.material = row.picked_material;
    f.name = row.picked_name;
    wizard.apply_catalog_results({f});
    wizard.select_catalog_result(0);
    drain();

    CHECK(wizard.selected_vendor().server_id == 7);
    CHECK(wizard.selected_filament().server_id == row.reused);
    if (row.reused < 0)
        return;
    CHECK(wizard.current_step() == SpoolWizardOverlay::Step::SPOOL_DETAILS);
    CHECK(wizard.spool_remaining_weight() == Catch::Approx(1000.0));

    wizard.on_create_requested();
    drain();
    CHECK(client.spoolman_mock().created_vendors.empty());
    CHECK(client.spoolman_mock().created_filaments.empty());
    REQUIRE(client.spoolman_mock().created_spools.size() == 1);
    CHECK(client.spoolman_mock().created_spools[0]["filament_id"] == 70);
}

TEST_CASE_METHOD(WizardCatalogFixture,
                 "saving a SpoolmanDB pick creates only what the server lacks",
                 "[spool_wizard][spoolman_db]") {
    client.spoolman_mock().add_vendor(7, "Polymaker");
    wizard.load_vendors();
    drain();

    SECTION("an existing vendor gets the new filament") {
        wizard.apply_catalog_results({catalog_filament()});
        wizard.select_catalog_result(0);
        drain();
        CHECK(wizard.selected_vendor().server_id == 7);
        CHECK(wizard.selected_filament().server_id == -1);

        wizard.on_create_requested();
        drain();
        CHECK(client.spoolman_mock().created_vendors.empty());
        REQUIRE(client.spoolman_mock().created_filaments.size() == 1);
        CHECK(client.spoolman_mock().created_filaments[0]["vendor_id"] == 7);
        CHECK(client.spoolman_mock().created_filaments[0]["settings_extruder_temp"] == 240);
    }

    SECTION("a vendor the server lacks is created with it") {
        ExternalFilament f = catalog_filament();
        f.manufacturer = "Prusament";
        wizard.apply_catalog_results({f});
        wizard.select_catalog_result(0);
        drain();
        CHECK(wizard.selected_vendor().server_id == -1);

        wizard.on_create_requested();
        drain();
        // The filament and spool follow the vendor only while the wizard is
        // on screen, which a unit test does not put it.
        REQUIRE(client.spoolman_mock().created_vendors.size() == 1);
        CHECK(client.spoolman_mock().created_vendors[0]["name"] == "Prusament");
    }
}

TEST_CASE_METHOD(WizardCatalogFixture, "an answer after the wizard closes is ignored",
                 "[spool_wizard][spoolman_db]") {
    client.defer_next("server.spoolman.proxy");
    wizard.run_catalog_search("poly");
    wizard.on_deactivating(DeactivateReason::NavigateAway);
    client.fire_deferred("server.spoolman.proxy");
    drain();
    CHECK(wizard.catalog_results().empty());
}

TEST_CASE_METHOD(WizardCatalogFixture, "picking a result stops a search still settling",
                 "[spool_wizard][spoolman_db]") {
    client.spoolman_mock().add_vendor(7, "Polymaker");
    wizard.load_vendors();
    drain();
    wizard.apply_catalog_results({catalog_filament()});
    REQUIRE(wizard.catalog_state() == SpoolWizardOverlay::CatalogState::Results);

    // A keystroke is still debouncing when the row is tapped.
    wizard.on_search_key();
    wizard.select_catalog_result(0);
    drain();
    process_lvgl(static_cast<int>(2 * helix::ui::kDefaultSearchDebounceMs));
    drain();

    // The settled search never ran over the pick.
    CHECK(wizard.current_step() == SpoolWizardOverlay::Step::SPOOL_DETAILS);
    CHECK(wizard.catalog_state() == SpoolWizardOverlay::CatalogState::Results);
}

TEST_CASE_METHOD(WizardCatalogFixture,
                 "Back from a SpoolmanDB pick lands on the vendor's filaments",
                 "[spool_wizard][spoolman_db]") {
    client.spoolman_mock().add_vendor(7, "Polymaker");
    client.spoolman_mock().add_filament(70, 7, "PLA", "1A1A1A", "PolyLite PLA Black");
    wizard.load_vendors();
    drain();
    wizard.apply_catalog_results({catalog_filament()});
    wizard.select_catalog_result(0);
    drain();
    REQUIRE(wizard.current_step() == SpoolWizardOverlay::Step::SPOOL_DETAILS);

    wizard.navigate_back();
    CHECK(wizard.current_step() == SpoolWizardOverlay::Step::FILAMENT);
    CHECK(
        std::any_of(wizard.all_filaments().begin(), wizard.all_filaments().end(),
                    [](const SpoolWizardOverlay::FilamentEntry& e) { return e.server_id == 70; }));
}

TEST_CASE_METHOD(WizardCatalogFixture, "closing the wizard frees its search timer",
                 "[spool_wizard][spoolman_db]") {
    auto timer_count = []() {
        int n = 0;
        for (lv_timer_t* t = lv_timer_get_next(nullptr); t; t = lv_timer_get_next(t)) {
            ++n;
        }
        return n;
    };
    process_lvgl(20);
    const int before = timer_count();
    for (int i = 0; i < 5; ++i) {
        wizard.on_search_key();
        wizard.on_deactivating(DeactivateReason::NavigateAway);
        process_lvgl(20);
    }
    CHECK(timer_count() <= before);
}

namespace {

struct CacheReset {
    CacheReset() {
        SpoolmanCatalogSearch::reset_cache();
    }
    ~CacheReset() {
        SpoolmanCatalogSearch::reset_cache();
    }
};

/// An error shaped as Moonraker sends it over JSON-RPC.
MoonrakerError moonraker_error(int code, const char* message) {
    return MoonrakerError::from_json_rpc({{"code", code}, {"message", message}},
                                         "server.spoolman.proxy");
}

/// Spoolman's 404 through the proxy (moonraker/common.py maps 404 to -32601).
MoonrakerError route_missing() {
    return moonraker_error(-32601, "Not Found");
}

} // namespace

TEST_CASE("SpoolmanCatalogSearch caches availability per connection", "[spoolman_db]") {
    CacheReset reset;

    CHECK(SpoolmanCatalogSearch::availability(5) == Availability::Unknown);

    SECTION("a successful search makes it available on that connection only") {
        SpoolmanCatalogSearch::record_success(5);
        CHECK(SpoolmanCatalogSearch::availability(5) == Availability::Available);
        CHECK(SpoolmanCatalogSearch::availability(6) == Availability::Unknown);
    }

    SECTION("Spoolman's 404, relayed as -32601, makes it unavailable") {
        SpoolmanCatalogSearch::record_error(5, route_missing());
        CHECK(SpoolmanCatalogSearch::availability(5) == Availability::Unavailable);
    }

    SECTION("a missing proxy method proves nothing about the route") {
        SpoolmanCatalogSearch::record_error(5, moonraker_error(-32601, "Method not found"));
        CHECK(SpoolmanCatalogSearch::availability(5) == Availability::Unknown);
    }

    SECTION("any other error proves nothing about the route") {
        SpoolmanCatalogSearch::record_success(5);
        SpoolmanCatalogSearch::record_error(5, moonraker_error(500, "Internal Server Error"));
        CHECK(SpoolmanCatalogSearch::availability(5) == Availability::Available);

        SpoolmanCatalogSearch::record_error(7, MoonrakerError::connection_lost("x"));
        CHECK(SpoolmanCatalogSearch::availability(7) == Availability::Unknown);
    }
}

TEST_CASE("slicer_material is the material the slicer and AFC understand",
          "[spoolman_db][filament_naming]") {
    CHECK(filament::slicer_material("ABS+") == "ABS");
    CHECK(filament::slicer_material("PLA+") == "PLA");
    CHECK(filament::slicer_material("Silk PLA") == "PLA");
    CHECK(filament::slicer_material("PLA-CF") == "PLA-CF");
    CHECK(filament::slicer_material(" PETG ") == "PETG");
    CHECK(filament::slicer_material("").empty());
    // A filled grade the library lacks keeps its filler on the base polymer.
    CHECK(filament::slicer_material("PA12-CF") == "PA-CF");
    CHECK(filament::slicer_material("PA66-CF") == "PA-CF");
    CHECK(filament::slicer_material("PAHT-CF") == "PA-CF");
    CHECK(filament::slicer_material("PA6-GF") == "PA-GF");
    CHECK(filament::slicer_material("PA6-CF") == "PA6-CF");
}

TEST_CASE("find_similar_filament offers the nearest colour of the same material",
          "[spoolman_db][filament_naming]") {
    auto make = [](int id, const char* material, const char* hex) {
        FilamentInfo f;
        f.id = id;
        f.material = material;
        f.color_hex = hex;
        return f;
    };
    // A vendor's records as one Spoolman holds them, plus a legacy record
    // filed under its precise type.
    const std::vector<FilamentInfo> filaments{
        make(72, "ABS", "000000"),  make(73, "ABS", "636363"),   make(20, "ABS", "B6B6B6"),
        make(30, "PETG", "4A4A4A"), make(117, "ABS+", "505050"),
    };
    struct Row {
        const char* what;
        const char* material;
        const char* hex;
        int exclude;
        int offered; // 0 = nothing
    };
    const Row rows[] = {
        {"the nearest grey of the same material", "ABS", "#4A4A4A", 0, 117},
        {"a record filed under the precise type counts as its material", "ABS", "525252", 0, 117},
        {"the spool's own record is skipped", "ABS", "525252", 117, 73},
        {"another material, however close the colour", "PLA", "4A4A4A", 0, 0},
        {"a colour past the tolerance", "ABS", "FF0000", 0, 0},
        {"no colour", "ABS", "", 0, 0},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.what) {
            const FilamentInfo* f =
                helix::spoolman::find_similar_filament(filaments, r.material, r.hex, r.exclude);
            CHECK((f ? f->id : 0) == r.offered);
        }
    }
    // A string that is not a colour normalizes to none, so it offers nothing.
    CHECK(helix::spoolman::normalize_color_hex("red").empty());
    CHECK(helix::spoolman::normalize_color_hex("12345").empty());
    // Names compare by words: case, padding and whitespace runs do not count.
    CHECK(helix::spoolman::normalized_name("  PLA \t  Matte\nBlack ") == "pla matte black");
}

TEST_CASE_METHOD(WizardCatalogFixture,
                 "a filament typed before the server's list arrives merges with the server's "
                 "only when material, name and color all match",
                 "[spool_wizard]") {
    client.spoolman_mock().add_vendor(7, "Polymaker");
    client.spoolman_mock().add_filament(80, 7, "PLA", "000000", "Jet Black");
    wizard.load_vendors();
    drain();
    const auto& vendors = wizard.filtered_vendors();
    const auto polymaker = std::find_if(vendors.begin(), vendors.end(),
                                        [](const auto& v) { return v.server_id == 7; });
    REQUIRE(polymaker != vendors.end());
    wizard.select_vendor(static_cast<int>(polymaker - vendors.begin()));
    REQUIRE(wizard.selected_vendor().server_id == 7);
    wizard.load_filaments(); // the answer is queued, not yet applied

    helix::ui::NewFilamentDraft draft;
    draft.material = "PLA";
    draft.name = "Jet Black PLA "; // as the list shows it, with a trailing space typed
    draft.color_hex = GENERATE(as<std::string>{}, "000000", "FF0000");
    CAPTURE(draft.color_hex);
    REQUIRE(wizard.add_new_filament(draft));
    drain();

    const auto jet_blacks = std::count_if(
        wizard.all_filaments().begin(), wizard.all_filaments().end(),
        [](const auto& f) { return f.material == "PLA" && f.name.rfind("Jet Black PLA", 0) == 0; });
    if (draft.color_hex == "000000") {
        // The server's own record stands in for it.
        CHECK(jet_blacks == 1);
        CHECK(wizard.selected_filament().server_id == 80);
    } else {
        // Another color under the same name is another filament.
        CHECK(jet_blacks == 2);
        CHECK(wizard.selected_filament().server_id < 0);
        CHECK(wizard.selected_filament().name == "Jet Black PLA");
    }
}

TEST_CASE_METHOD(WizardCatalogFixture,
                 "a typed filament Spoolman already stores is reused, in another color created",
                 "[spool_wizard]") {
    client.spoolman_mock().add_vendor(7, "Polymaker");
    client.spoolman_mock().add_filament(80, 7, "PLA", "000000", "Jet Black");
    wizard.load_vendors();
    drain();
    const auto& vendors = wizard.filtered_vendors();
    const auto polymaker = std::find_if(vendors.begin(), vendors.end(),
                                        [](const auto& v) { return v.server_id == 7; });
    REQUIRE(polymaker != vendors.end());
    wizard.select_vendor(static_cast<int>(polymaker - vendors.begin()));

    helix::ui::NewFilamentDraft draft;
    draft.material = "PLA";
    draft.name = "Jet Black";
    const bool stored = GENERATE(true, false);
    draft.color_hex = stored ? "000000" : "FF0000";
    REQUIRE(wizard.add_new_filament(draft));
    drain();
    REQUIRE(wizard.selected_filament().server_id < 0);

    wizard.on_create_requested();
    drain();
    CHECK(client.spoolman_mock().created_filaments.size() == (stored ? 0 : 1));
    if (stored) {
        REQUIRE(client.spoolman_mock().created_spools.size() == 1);
        CHECK(client.spoolman_mock().created_spools[0]["filament_id"] == 80);
    }
}
