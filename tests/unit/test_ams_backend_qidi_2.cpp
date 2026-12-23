// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_backend_qidi_fixtures.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/zero_lane_numbering.h"
#include "ams_backend_mock.h"
#include "ams_backend_qidi.h"
#include "ams_device_action_value.h"
#include "ams_error.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/temperature_units.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_source_store.h"
#include "moonraker_api_mock.h"
#include "notice.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/qidi_box_test_access.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"
#include "ui/ams_drawing_utils.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsAction;
using helix::AmsBackendQidi;
using helix::AmsType;
using helix::DryerInfo;
using helix::kAmsDefaultSlotColor;
using helix::PathTopology;
using helix::QidiBoxTestAccess;
using helix::SlotInfo;
using helix::SlotStatus;
using json = nlohmann::json;

using helix::test::clear_as_the_menu_does;
using helix::test::kControllerGenericPla;
using helix::test::kStockFilasExcerpt;
using helix::test::make_controller_slot_notification;
using helix::test::offers_try_again;
using helix::test::PausedPrint;
using helix::test::QidiHomingGuardFixture;
using helix::test::QidiTmpCacheDir;
using helix::test::RecordingQidiBackend;
using helix::test::RecordingQidiWithApi;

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

TEST_CASE("QIDI Box dries with the box's timer commands, else the bare heater",
          "[ams][qidi_box][dryer][write_path]") {
    struct Row {
        const char* name;
        bool timer;
        bool start;
        float temp;
        const char* sent; // nullptr = refused
    };
    const Row rows[] = {
        {"start with a timer", true, true, 55.0f, "ENABLE_BOX_DRY BOX=1 TEMP=55 END_TIME=4"},
        {"start without one", false, true, 55.0f,
         "SET_HEATER_TEMPERATURE HEATER=heater_box1 TARGET=55"},
        {"start out of range", false, true, 150.0f, nullptr},
        {"stop with a timer", true, false, 0.0f, "DISABLE_BOX_DRY BOX=1"},
        {"stop without one", false, false, 0.0f,
         "SET_HEATER_TEMPERATURE HEATER=heater_box1 TARGET=0"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::StartedBackend<RecordingQidiBackend> backend;
        QidiBoxTestAccess::set_drying_timer_supported(backend, row.timer);
        const auto err = row.start ? backend.start_drying(row.temp, 240) : backend.stop_drying(0);
        if (row.sent) {
            CHECK(err.success());
            REQUIRE(backend.sent.size() == 1);
            CHECK(backend.sent[0] == row.sent);
        } else {
            CHECK_FALSE(err.success());
            CHECK(backend.sent.empty());
        }
    }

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

TEST_CASE("QIDI Box weight update writes none of the box's identity variables",
          "[ams][qidi_box][write_path][1652]") {
    helix::test::StartedBackend<RecordingQidiBackend> backend;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    // A loaded vendor table makes apply_user_edit write vendor_slot for any slot,
    // so a weight that reached it would show up in what was sent.
    REQUIRE(QidiBoxTestAccess::vendor_count(backend) > 0);

    // What the consumption meter's pause and completion flushes do.
    backend.update_slot_weight(0, 500.0f, -1.0f, /*persist=*/true);

    CHECK(backend.sent.empty());
}

TEST_CASE("QIDI Box refuses a material with no filament list row and writes nothing",
          "[ams][qidi_box][write_path]") {
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    auto& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    fire_vars(backend, json{{"filament_slot1", 1}, {"color_slot1", 18}, {"vendor_slot1", 1}});

    SlotInfo info = backend.get_slot_info(1);
    info.material = "NYLON-X";
    info.color_rgb = 0xFAFAFA;
    const auto err = backend.commit_user_edit(1, backend.get_slot_info(1), info);

    // The editor's inline line names the reason; the Box keeps what it held.
    REQUIRE_FALSE(err.success());
    CHECK(err.user_msg.find("NYLON-X") != std::string::npos);
    CHECK(backend.sent.empty());
    CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 1).has_value());
    CHECK_FALSE(helix::ams::lane_sources(harness.lane(1)).pending.has_value());
    CHECK(backend.get_slot_info(1).material == "PLA");
}

TEST_CASE("QIDI Box refuses a material before its filament list loads",
          "[ams][qidi_box][write_path]") {
    helix::test::StartedBackend<RecordingQidiBackend> backend;
    SlotInfo info;
    info.material = "PLA";
    const auto err = helix::test::apply_edit(backend, 0, info);
    REQUIRE_FALSE(err.success());
    CHECK(err.user_msg.find("not loaded") != std::string::npos);
    CHECK(backend.sent.empty());
}

TEST_CASE("QIDI Box shows and records the palette colour the Box holds, not the pick",
          "[ams][qidi_box][write_path]") {
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    auto& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    fire_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    // 0x0A0B0C is nearest palette row 2 (#060606).
    SlotInfo info = backend.get_slot_info(0);
    info.color_rgb = 0x0A0B0Cu;
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), info).success());

    CHECK(std::find(backend.sent.begin(), backend.sent.end(),
                    "SAVE_VARIABLE VARIABLE=color_slot0 VALUE=2") != backend.sent.end());
    // Shown at once, before any echo, and the record carries the same row.
    CHECK(backend.get_slot_info(0).color_rgb == 0x060606u);
    const auto record = QidiBoxTestAccess::get_override(backend, 0);
    REQUIRE(record.has_value());
    CHECK(record->color_rgb == 0x060606u);

    // The echo of row 2 ends the edit: nothing is left waiting on it.
    fire_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 2}, {"vendor_slot0", 1}});
    CHECK_FALSE(helix::ams::lane_sources(harness.lane(0)).pending.has_value());
    CHECK(backend.get_slot_info(0).color_rgb == 0x060606u);
}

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

TEST_CASE("QIDI Box a brand the vendor table lacks shows from the lane record", "[ams][qidi_box]") {
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    auto& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    fire_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    // A brand the vendor table lacks is written as Generic (row 0).
    SlotInfo info = backend.get_slot_info(0);
    info.brand = "Polymaker";
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), info).success());
    CHECK(std::find(backend.sent.begin(), backend.sent.end(),
                    "SAVE_VARIABLE VARIABLE=vendor_slot0 VALUE=0") != backend.sent.end());

    fire_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 0}});
    CHECK(backend.get_slot_info(0).brand == "Polymaker");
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

TEST_CASE("QIDI Box apply_user_edit carries an explicit zero for a cleared field",
          "[ams][qidi_box][write_path][1633]") {
    // Without the zero the Box keeps restating the old row and the user's
    // clear never reaches the variables. An untouched material is not rewritten.
    struct Row {
        const char* name;
        bool clear_material; // otherwise the colour is cleared
        const char* fila;    // the filament_slot0 write, "" for none
        const char* color;
        int echo_fila;
        int echo_color;
    };
    for (const Row& row :
         {Row{"material cleared", true, "SAVE_VARIABLE VARIABLE=filament_slot0 VALUE=0",
              "SAVE_VARIABLE VARIABLE=color_slot0 VALUE=18", 0, 18},
          Row{"colour cleared", false, "", "SAVE_VARIABLE VARIABLE=color_slot0 VALUE=0", 11, 0}}) {
        INFO(row.name);
        helix::test::RegisteredWired<RecordingQidiBackend> harness;
        auto& backend = *harness;
        QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
        fire_vars(backend, json{{"box_count", 1},
                                {"filament_slot0", 11},
                                {"color_slot0", 18},
                                {"vendor_slot0", 2}});

        SlotInfo info = backend.get_slot_info(0);
        if (row.clear_material) {
            info.material.clear();
        } else {
            info.color_rgb = kAmsDefaultSlotColor;
        }
        helix::test::edit_slot_as_user(backend, 0, info);

        const auto written = [&backend](const std::string& prefix) {
            for (const auto& g : backend.sent) {
                if (g.rfind(prefix, 0) == 0) {
                    return g;
                }
            }
            return std::string{};
        };
        CHECK(written("SAVE_VARIABLE VARIABLE=filament_slot0") == row.fila);
        CHECK(written("SAVE_VARIABLE VARIABLE=color_slot0") == row.color);

        // The zero echoing back is ours, not a spool swap.
        fire_vars(backend, json{{"box_count", 1},
                                {"filament_slot0", row.echo_fila},
                                {"color_slot0", row.echo_color},
                                {"vendor_slot0", 2}});
        CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());
    }

    // A field the Box never held has nothing to clear and invents no write.
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    auto& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    SlotInfo info;
    info.color_rgb = 0xFF362D;
    REQUIRE(helix::test::apply_edit(backend, 1, info).success());
    for (const auto& g : backend.sent) {
        CHECK(g.rfind("SAVE_VARIABLE VARIABLE=filament_slot1", 0) != 0);
    }
}

// Error-center bridge: current_error()

TEST_CASE("QIDI Box raises a fault for the first blocked slot and clears it",
          "[ams][qidi_box][error-center]") {
    helix::test::StartedBackend<RecordingQidiBackend> backend;
    const auto slots = [&backend](int s0, int s1) {
        fire_vars(backend, json{{"enable_box", 1},
                                {"box_count", 1},
                                {"slot0", s0},
                                {"slot1", s1},
                                {"slot2", 0},
                                {"slot3", 2}});
    };
    CHECK_FALSE(backend.current_error().has_value());
    // A persisted retry_step with every slot healthy is stale, not a fault.
    fire_vars(backend, json{{"retry_step", "QDE_004_006_2"}});
    slots(1, 1);
    CHECK_FALSE(backend.current_error().has_value());
    CHECK(backend.get_system_info().action == AmsAction::IDLE);

    // Cleared, or it would word the fault on the second slot below.
    fire_vars(backend, json{{"retry_step", ""}});
    slots(1, -3);
    const auto ev = backend.current_error();
    REQUIRE(ev.has_value());
    CHECK(ev->source == helix::ErrorSource::QIDI);
    CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
    CHECK_FALSE(ev->title.empty());
    CHECK(ev->detail.find("Slot 2") != std::string::npos);
    CHECK(ev->sticky);
    // A dialog with no button cannot be closed, so there is one dismiss, which
    // sends nothing.
    REQUIRE(ev->recovery_actions.size() == 1);
    CHECK(ev->recovery_actions[0].gcode.empty());
    // AmsErrorBridge fires on the transition into ERROR.
    CHECK(backend.get_system_info().action == AmsAction::ERROR);

    slots(-1, -2);
    CHECK(backend.current_error()->detail.find("Slot 1") != std::string::npos);
    slots(1, 1);
    CHECK_FALSE(backend.current_error().has_value());
    CHECK(backend.get_system_info().action != AmsAction::ERROR);

    fire_vars(backend, json{{"box_count", 2}, {"slot5", -3}});
    REQUIRE(backend.current_error().has_value());
    CHECK(backend.current_error()->detail.find("Slot 6") != std::string::npos);
}

// Both slotN and retry_step persist across restarts, and a one-tap heat and
// filament move is offered only for the slot the dialog names, in a paused
// print.
TEST_CASE("QIDI Box offers Retry only for the named slot of a paused print",
          "[ams][qidi_box][error-center][qidi]") {
    struct Row {
        const char* name;
        bool paused;
        int slot0;
        const char* retry_step; // slot1 is always blocked
        int named_lane;         // the dialog's slot, 0-based
        bool offers;
    };
    for (const Row& row : {
             Row{"retry_step names it", true, 1, "QDE_004_001_2", 1, true},
             Row{"not in a paused print", false, 1, "QDE_004_001_2", 1, false},
             Row{"retry_step names another slot", true, 1, "QDE_004_001_3", 1, false},
             // `_00` is the firmware's "no slot".
             Row{"retry_step names no slot", true, 1, "QDE_004_001_00", 1, false},
             Row{"two blocked, the step is the second's", true, -1, "QDE_004_001_2", 0, false},
             Row{"two blocked, the step is the first's", true, -1, "QDE_004_001_1", 0, true},
         }) {
        INFO(row.name);
        helix::test::StartedBackend<RecordingQidiBackend> backend;
        std::optional<PausedPrint> paused;
        if (row.paused) {
            paused.emplace();
        }
        fire_vars(backend, json{{"enable_box", 1},
                                {"box_count", 1},
                                {"slot0", row.slot0},
                                {"slot1", -1},
                                {"retry_step", row.retry_step}});

        const auto ev = backend.current_error();
        REQUIRE(ev.has_value());
        CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
        const std::string label = "Slot " + std::to_string(row.named_lane + 1);
        CHECK(ev->detail.find(label) != std::string::npos);
        CHECK(offers_try_again(ev) == row.offers);
        if (row.offers) {
            CHECK(ev->code == "QDE_004_001");
            CHECK(ev->title.find(label) != std::string::npos);
            REQUIRE(ev->recovery_actions.size() == 2);
            CHECK(ev->recovery_actions[0].gcode == "TRY_MOVE_AGAIN");
            // The action carries the slot it moves filament on.
            CHECK(ev->recovery_actions[0].acts_on_lane == row.named_lane);
            CHECK(ev->recovery_actions[1].gcode.empty());
        }
    }
}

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
