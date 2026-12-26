// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_backend_qidi_fixtures.h"
#include "../test_helpers/backend_user_edit.h"
#include "ams_backend_mock.h"
#include "ams_backend_qidi.h"
#include "ams_error.h"
#include "ams_types.h"
#include "core/temperature_units.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_source_store.h"
#include "macro_param_cache.h"
#include "moonraker_api_mock.h"
#include "printer_state.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/qidi_box_test_access.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsBackendQidi;
using helix::DryerInfo;
using helix::kAmsDefaultSlotColor;
using helix::QidiBoxTestAccess;
using helix::SlotInfo;
using json = nlohmann::json;
using helix::test::kStockFilasExcerpt;
using helix::test::offers_try_again;
using helix::test::RecordingQidiBackend;

TEST_CASE("QIDI Box per-unit dryer: box1 drying, box2 idle -> distinct DryerInfo",
          "[ams][qidi_box][dryer][multi-unit]") {
    helix::test::StartedBackend<AmsBackendQidi> backend;
    // Expand to 2 boxes.
    fire_vars(backend, json{{"box_count", 2}});

    // Deterministic clock so remaining_min is stable.
    QidiBoxTestAccess::set_clock(backend, [] { return std::time_t{1'000'000}; });
    QidiBoxTestAccess::set_drying_timer_supported(backend, true);

    // Box1 heating to 55C @ 48C now; box2 idle heater.
    backend.fire_status(
        json{{"heater_generic heater_box1", json{{"temperature", 48.0}, {"target", 55.0}}},
             {"heater_generic heater_box2", json{{"temperature", 24.0}, {"target", 0.0}}}});

    // Box1 has an active drying end_time 30 min out; box2 none.
    QidiBoxTestAccess::apply_box_extras(
        backend, json{{"box_drying_state", json{{"box1", json{{"end_time", 1'000'000 + 30 * 60}}},
                                                {"box2", json{{"end_time", 0}}}}}});

    DryerInfo d0 = QidiBoxTestAccess::get_dryer(backend, 0);
    DryerInfo d1 = QidiBoxTestAccess::get_dryer(backend, 1);

    REQUIRE(d0.active);
    REQUIRE(d0.target_temp_c == Catch::Approx(55.0f).epsilon(0.01));
    REQUIRE(d0.current_temp_c == Catch::Approx(48.0f).epsilon(0.01));
    REQUIRE(d0.remaining_min == 30);

    REQUIRE_FALSE(d1.active);
    REQUIRE(d1.target_temp_c == Catch::Approx(0.0f).epsilon(0.01));
    REQUIRE(d1.remaining_min == 0);
}

TEST_CASE("QIDI Box config query refines max temp (heater_generic section)",
          "[ams][qidi_box][dryer]") {
    AmsBackendQidi backend(nullptr, nullptr);
    QidiBoxTestAccess::apply_config_settings(
        backend, json{{"heater_generic heater_box1", json{{"max_temp", 80.0}}}});
    REQUIRE(QidiBoxTestAccess::get_dryer(backend).max_temp_c == Catch::Approx(80.0f));
}

TEST_CASE("QIDI Box dries on a timer the printer keeps, or not at all",
          "[ams][qidi_box][dryer][write_path]") {
    struct Row {
        const char* name;
        bool timer;
        bool macros;
        bool start;
        float temp;
        const char* sent; // nullptr = refused
    };
    const Row rows[] = {
        {"start with a timer", true, false, true, 55.0f, "ENABLE_BOX_DRY BOX=1 TEMP=55 END_TIME=4"},
        {"start on the macro", false, true, true, 55.0f,
         "HELIX_BOX_DRY BOX=1 TEMP=55 MINUTES=240 END=1014400"},
        {"start with nothing to end it", false, false, true, 55.0f, nullptr},
        {"start out of range", false, true, true, 150.0f, nullptr},
        {"stop with a timer", true, false, false, 0.0f, "DISABLE_BOX_DRY BOX=1"},
        {"stop with the macro", false, true, false, 0.0f,
         "SET_HEATER_TEMPERATURE HEATER=heater_box1 TARGET=0\nHELIX_BOX_DRY_STOP BOX=1"},
        {"stop without it", false, false, false, 0.0f,
         "SET_HEATER_TEMPERATURE HEATER=heater_box1 TARGET=0"},
    };
    auto& macros = helix::MacroParamCache::instance();
    for (const auto& row : rows) {
        INFO(row.name);
        macros.clear();
        if (row.macros) {
            macros.populate_from_configfile(json::object(), {"HELIX_BOX_DRY"});
        }
        helix::test::StartedBackend<RecordingQidiBackend> backend;
        QidiBoxTestAccess::set_drying_timer_supported(backend, row.timer);
        QidiBoxTestAccess::set_clock(backend, [] { return std::time_t{1'000'000}; });
        const auto err = row.start ? backend.start_drying(row.temp, 240) : backend.stop_drying(0);
        if (row.sent) {
            CHECK(err.success());
            CHECK(backend.script() == row.sent);
            // A heated box reads as running, so the user can stop it.
            CHECK((row.timer || QidiBoxTestAccess::get_dryer(backend).active == row.start));
        } else {
            CHECK_FALSE(err.success());
            CHECK(backend.sent.empty());
        }
    }

    // A retarget re-arms the timer on what is left, and the end the macro keeps
    // restores the countdown after a restart.
    macros.populate_from_configfile(json::object(), {"HELIX_BOX_DRY"});
    helix::test::StartedBackend<RecordingQidiBackend> running;
    QidiBoxTestAccess::set_clock(running, [] { return std::time_t{1'000'000}; });
    QidiBoxTestAccess::set_steady_s(running, 0);
    running.fire_status(json{{"heater_generic heater_box1", json{{"target", 55.0}}},
                             {"gcode_macro HELIX_BOX_DRY", json{{"end_1", 1'000'000 + 90 * 60}}}});
    CHECK(QidiBoxTestAccess::get_dryer(running).remaining_min == 90);
    CHECK(running.update_drying(60.0f).success());
    REQUIRE(running.sent.size() == 1);
    CHECK(running.sent[0] == "HELIX_BOX_DRY BOX=1 TEMP=60 MINUTES=90 END=1005400");

    // A refused retarget leaves the running cycle as it was.
    running.reject = true;
    CHECK(running.update_drying(65.0f, 30).success());
    CHECK(QidiBoxTestAccess::get_dryer(running).target_temp_c == 60.0f);
    CHECK(QidiBoxTestAccess::get_dryer(running).remaining_min == 90);

    // A refused stop leaves the box reading as heating, and the overrun off below armed.
    CHECK(running.stop_drying(0).success());
    CHECK(QidiBoxTestAccess::get_dryer(running).active);
    CHECK(QidiBoxTestAccess::get_dryer(running).remaining_min == 90);

    // Heat a minute past its end is turned off from here, once, whatever the wall clock
    // says; box_extras owns its own.
    QidiBoxTestAccess::set_clock(running, [] { return std::time_t{2'000'000}; });
    const json heating{{"heater_generic heater_box1", json{{"target", 60.0}}}};
    for (const bool timer : {true, false}) {
        running.sent.clear();
        QidiBoxTestAccess::set_drying_timer_supported(running, timer);
        for (const int now : {5'459, 5'460, 5'461}) {
            QidiBoxTestAccess::set_steady_s(running, now);
            running.fire_status(heating);
            CHECK(running.sent.size() == (timer || now < 5'460 ? 0 : 1));
        }
    }
    CHECK(running.sent.back() == "SET_HEATER_TEMPERATURE HEATER=heater_box1 TARGET=0");
    macros.clear();

    // The refusal names the range in the display unit (the per-test reset restores °C).
    helix::units::set_display_temp_unit(helix::units::TempUnit::Fahrenheit);
    helix::test::StartedBackend<RecordingQidiBackend> backend;
    const std::string hint = backend.start_drying(150.0f, 240).suggestion;
    CHECK(hint.find("°F") != std::string::npos);
    CHECK(hint.find("°C") == std::string::npos);
}

TEST_CASE("QIDI Box apply_filas_list ignores bad sections and atomically swaps",
          "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    // First load populates all three maps.
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    REQUIRE(QidiBoxTestAccess::get_color(backend, 1).has_value());

    // Reload with only fila data + a typo'd section — colordict/vendor should
    // be cleared (atomic replace), not merged.
    QidiBoxTestAccess::apply_filas_list(backend, R"INI(
[colourdict]
1 = #112233

[fila3]
filament = PLA Metal
type = PLA
min_temp = 190
max_temp = 240
)INI");
    REQUIRE(QidiBoxTestAccess::get_profile(backend, 3).has_value());
    // Old fila1 gone (replaced).
    REQUIRE_FALSE(QidiBoxTestAccess::get_profile(backend, 1).has_value());
    // Typo'd [colourdict] not accepted, old palette wiped.
    REQUIRE(QidiBoxTestAccess::color_count(backend) == 0);
    REQUIRE(QidiBoxTestAccess::vendor_count(backend) == 0);
}

// Read-path resolution: slot_rfid_ ids → SlotInfo material/color/brand
// Once the filas list is cached, parse_save_variables must resolve the raw
// filament_slot/color_slot/vendor_slot indices onto the SlotInfo fields the
// UI reads (material, color_rgb, brand) — in addition to the nozzle temps it
// already applied.

TEST_CASE("QIDI Box read path resolves known ids and leaves unknown ones blank",
          "[ams][qidi_box]") {
    { // no filament list yet: the ids are kept and nothing is resolved
        helix::test::StartedBackend<AmsBackendQidi> backend;
        fire_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 1}, {"vendor_slot0", 1}});
        CHECK(backend.get_slot_info(0).material.empty());
        CHECK(backend.get_slot_info(0).color_rgb == kAmsDefaultSlotColor);
        CHECK(QidiBoxTestAccess::filament_id(backend, 0) == 1);
    }
    helix::test::StartedBackend<AmsBackendQidi> backend;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    fire_vars(backend, json{{"filament_slot0", 77}, {"color_slot0", 99}, {"vendor_slot0", 88}});
    CHECK(backend.get_slot_info(0).material.empty());
    CHECK(backend.get_slot_info(0).brand.empty());
    CHECK(backend.get_slot_info(0).color_rgb == kAmsDefaultSlotColor);

    fire_vars(backend, json{{"filament_slot0", 11}, {"color_slot0", 18}, {"vendor_slot0", 2}});
    const auto s = backend.get_slot_info(0);
    CHECK(s.material == "ABS");
    CHECK(s.color_rgb == 0xFF362D);
    CHECK(s.brand == "eSUN");
    CHECK(s.nozzle_temp_min == 240);
    CHECK(s.nozzle_temp_max == 280);
}

// Reverse lookups (pure) for apply_user_edit()

TEST_CASE("QIDI Box resolves an edit's fields to the Box's table rows", "[ams][qidi_box]") {
    std::map<int, AmsBackendQidi::FilaProfile> profiles;
    profiles[1] = {"PLA Rapido", "PLA", 190, 240, 0, 0};
    profiles[11] = {"ABS Rapido", "ABS", 240, 280, 0, 45};
    profiles[42] = {"PETG-CF", "PETG-CF", 240, 270, 0, 45};
    // A case-insensitive name match wins, then the first row of the type.
    CHECK(QidiBoxTestAccess::resolve_fila_id(profiles, "ABS", "abs rapido") == 11);
    CHECK(QidiBoxTestAccess::resolve_fila_id(profiles, "pla", "") == 1);
    CHECK(QidiBoxTestAccess::resolve_fila_id(profiles, "NYLON", "Whatever") == 0);

    // Near-white, near-black, red: the nearest entry.
    const std::map<int, uint32_t> palette{{1, 0xFAFAFA}, {2, 0x060606}, {18, 0xFF362D}};
    CHECK(QidiBoxTestAccess::resolve_color_id(palette, 0xFFFFFF) == 1);
    CHECK(QidiBoxTestAccess::resolve_color_id(palette, 0x000000) == 2);
    CHECK(QidiBoxTestAccess::resolve_color_id(palette, 0xEE2020) == 18);
    CHECK(QidiBoxTestAccess::resolve_color_id({}, 0x123456) == 0);

    // An unknown brand takes the Generic row, when there is one.
    const std::map<int, std::string> vendors{{0, "Generic"}, {1, "QIDI"}, {2, "eSUN"}};
    CHECK(QidiBoxTestAccess::resolve_vendor_id(vendors, "esun") == 2);
    CHECK(QidiBoxTestAccess::resolve_vendor_id(vendors, "QIDI") == 1);
    CHECK(QidiBoxTestAccess::resolve_vendor_id(vendors, "Polymaker") == 0);
    CHECK(QidiBoxTestAccess::resolve_vendor_id({{5, "QIDI"}}, "Polymaker") == 0);
}

// apply_user_edit: write reverse-mapped ids back to save_variables

TEST_CASE("QIDI Box an edit that keeps the material leaves the Box's filament row",
          "[ams][qidi_box][write_path]") {
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    auto& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(
        backend, "[fila1]\nfilament = PLA Basic\ntype = PLA\n[fila7]\nfilament = PLA Rapido\n"
                 "type = PLA\n[colordict]\n18 = #FF362D\n[vendor_list]\n0 = Generic\n"
                 "1 = QIDI\n2 = eSUN\n");
    fire_vars(backend, json{{"filament_slot0", 7}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    REQUIRE(backend.get_slot_info(0).material == "PLA");

    // Only the brand moves; row 7 is still the product the Box holds.
    SlotInfo info = backend.get_slot_info(0);
    info.brand = "eSUN";
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), info).success());
    for (const auto& g : backend.sent) {
        CHECK(g.find("filament_slot0") == std::string::npos);
    }
    CHECK(std::find(backend.sent.begin(), backend.sent.end(),
                    "SAVE_VARIABLE VARIABLE=vendor_slot0 VALUE=2") != backend.sent.end());
}

TEST_CASE("QIDI Box Clear Spool zeroes each variable once", "[ams][qidi_box]") {
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    auto& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    fire_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    SlotInfo cleared = backend.get_slot_info(0);
    cleared.material.clear();
    cleared.color_rgb = kAmsDefaultSlotColor;
    cleared.brand.clear();
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), cleared).success());
    static_cast<helix::AmsBackend&>(backend).clear_slot_override(0);
    for (const char* variable : {"filament_slot0", "color_slot0", "vendor_slot0"}) {
        CAPTURE(variable);
        CHECK(std::count_if(backend.sent.begin(), backend.sent.end(), [variable](const auto& g) {
                  return g.find(variable) != std::string::npos;
              }) == 1);
    }
}

TEST_CASE("QIDI Box Clear Spool erases the record only once Klipper runs the clear",
          "[ams][qidi_box][clear]") {
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    auto& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    fire_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    SlotInfo branded = backend.get_slot_info(0);
    branded.brand = "eSUN";
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), branded).success());
    REQUIRE(QidiBoxTestAccess::get_override(backend, 0).has_value());

    // Clear Spool: the cleared edit, then the record's erase, while Klipper
    // has not yet answered the clear.
    backend.hold = true;
    SlotInfo cleared = backend.get_slot_info(0);
    cleared.material.clear();
    cleared.color_rgb = kAmsDefaultSlotColor;
    cleared.brand.clear();
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), cleared).success());
    static_cast<helix::AmsBackend&>(backend).clear_slot_override(0);
    REQUIRE(backend.held_complete);
    REQUIRE(QidiBoxTestAccess::get_override(backend, 0).has_value());

    SECTION("Klipper rejects it: the record stays") {
        MoonrakerError err;
        err.message = "rejected";
        backend.held_error(err);
        const auto record = QidiBoxTestAccess::get_override(backend, 0);
        REQUIRE(record.has_value());
        CHECK(record->brand == "eSUN");
    }
    SECTION("Klipper runs it: the record goes, with no empty one after it") {
        backend.held_complete();
        CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 0).has_value());
    }
}

TEST_CASE("QIDI Box a relink Klipper rejects keeps the linked spool's Spoolman details",
          "[ams][qidi_box][spoolman]") {
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    auto& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    fire_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    SlotInfo linked = backend.get_slot_info(0);
    linked.spoolman_id = 5;
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), linked).success());
    helix::ams::Observation spoolman(helix::ams::ObservationSource::Spoolman);
    spoolman.spoolman_id = 5;
    spoolman.brand = "Polymaker";
    helix::ams::ingest(harness.lane(0), spoolman);

    // The relink changes the Box's rows too, so it waits on Klipper.
    backend.hold = true;
    SlotInfo relinked = backend.get_slot_info(0);
    relinked.spoolman_id = 7;
    relinked.material = "ABS";
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), relinked).success());
    REQUIRE(backend.held_error);
    MoonrakerError err;
    err.message = "rejected";
    backend.held_error(err);

    const auto sources = helix::ams::lane_sources(harness.lane(0));
    REQUIRE(sources.spoolman.has_value());
    CHECK(sources.spoolman->brand == std::string("Polymaker"));
}

TEST_CASE("QIDI Box a product name picks the row and becomes the spool's name",
          "[ams][qidi_box][write_path]") {
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    auto& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    fire_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    SlotInfo info = backend.get_slot_info(0);
    info.material = "ABS Rapido";
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), info).success());
    CHECK(std::find(backend.sent.begin(), backend.sent.end(),
                    "SAVE_VARIABLE VARIABLE=filament_slot0 VALUE=11") != backend.sent.end());

    // The material line is what the Box holds; the pick is the spool's name.
    CHECK(backend.get_slot_info(0).material == "ABS");
    CHECK(backend.get_slot_info(0).spool_name == "ABS Rapido");
    const auto record = QidiBoxTestAccess::get_override(backend, 0);
    REQUIRE(record.has_value());
    CHECK(record->material == "ABS");
    CHECK(record->spool_name == "ABS Rapido");
}

TEST_CASE("QIDI Box a record's colour and material never fill what the Box states as unset",
          "[ams][qidi_box]") {
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    auto& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);

    // Another client zeroed the colour and filament rows; the record from an
    // earlier edit still names both.
    helix::ams::FilamentSlotOverride stale;
    stale.material = "ABS";
    stale.color_rgb = 0x060606u;
    stale.color_set = true;
    stale.brand = "eSUN";
    helix::ams::ingest(harness.lane(0), QidiBoxTestAccess::record_reading(backend, stale));
    fire_vars(backend, json{{"filament_slot0", 0}, {"color_slot0", 0}, {"vendor_slot0", 0}});

    const auto shown = backend.get_slot_info(0);
    CHECK(shown.material.empty());
    CHECK(shown.color_rgb == 0u);
    // The Box holds no brand of its own here, so the record's stands.
    CHECK(shown.brand == "eSUN");
}

TEST_CASE("QIDI Box apply_user_edit writes what its tables can express",
          "[ams][qidi_box][write_path]") {
    SlotInfo edit;
    edit.material = "ABS";
    edit.brand = "eSUN";
    edit.color_rgb = 0xFF362D;

    helix::test::StartedBackend<RecordingQidiBackend> backend;
    fire_vars(backend, json{{"box_count", 2}});
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    CHECK_FALSE(helix::test::apply_edit(backend, -1, edit).success());
    CHECK_FALSE(helix::test::apply_edit(backend, 99, edit).success());
    CHECK(backend.sent.empty());
    // A global slot on the second box.
    REQUIRE(helix::test::apply_edit(backend, 5, edit).success());
    CHECK(std::find(backend.sent.begin(), backend.sent.end(),
                    "SAVE_VARIABLE VARIABLE=filament_slot5 VALUE=11") != backend.sent.end());

    // Filament rows only, no palette or vendor list: those writes are skipped.
    helix::test::StartedBackend<RecordingQidiBackend> bare;
    QidiBoxTestAccess::apply_filas_list(bare, "[fila1]\nfilament = PLA Rapido\ntype = PLA\n"
                                              "min_temp = 190\nmax_temp = 240\n");
    edit.material = "PLA";
    edit.color_rgb = 0x123456;
    REQUIRE(helix::test::apply_edit(bare, 0, edit).success());
    CHECK(bare.sent == std::vector<std::string>{"SAVE_VARIABLE VARIABLE=filament_slot0 VALUE=1"});
}

// Error-center bridge: current_error()

TEST_CASE("QIDI Box console fault gets Retry only once retry_step names it",
          "[ams][qidi_box][error-center][qidi]") {
    helix::test::StartedBackend<RecordingQidiBackend> backend;
    const std::string line = "// Code:QDE_004_006; Message:Extruder loading failure.";
    helix::ClassifyContext paused;
    paused.is_paused = true;

    fire_vars(backend, json{{"enable_box", 1}, {"box_count", 1}, {"retry_step", "None"}});
    helix::ClassifyContext printing;
    printing.is_printing = true;
    CHECK_FALSE(offers_try_again(backend.classify_error(line, printing)));
    // The line usually lands before retry_step does: the Box still owns it,
    // and offers no Retry yet.
    const auto early = backend.classify_error(line, paused);
    REQUIRE(early.has_value());
    CHECK(early->code == "QDE_004_006");
    CHECK_FALSE(offers_try_again(early));

    // retry_step now names this fault on slot 1, but the line names no slot:
    // the text would not say which slot Retry moves filament on.
    fire_vars(backend, json{{"retry_step", "QDE_004_006_1"}});
    const auto ev = backend.classify_error(line, paused);
    REQUIRE(ev.has_value());
    CHECK(ev->code == "QDE_004_006");
    CHECK_FALSE(offers_try_again(ev));

    // A different code is not the step TRY_MOVE_AGAIN would re-run.
    CHECK_FALSE(offers_try_again(backend.classify_error(
        "// Code:QDE_004_009; Message:Extruder unloading failure.", paused)));

    // A line naming another slot than retry_step's is not that step either.
    fire_vars(backend, json{{"retry_step", "QDE_004_001_2"}});
    const auto other_slot = backend.classify_error(
        "!!Code:QDE_004_001; Message:Slot loading failure, please check the trigger, please "
        "reload 1C.",
        paused);
    REQUIRE(other_slot.has_value());
    CHECK_FALSE(offers_try_again(other_slot));
    const auto named = backend.classify_error(
        "!!Code:QDE_004_001; Message:Slot loading failure, please check the trigger, please "
        "reload 1B.",
        paused);
    REQUIRE(offers_try_again(named));
    // The tap re-checks the pause: the print can end while the dialog is up.
    CHECK(named->recovery_actions[0].requires_paused);
}
