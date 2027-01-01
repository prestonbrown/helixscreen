// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_backend_qidi_fixtures.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "ams_backend_mock.h"
#include "ams_backend_qidi.h"
#include "ams_error.h"
#include "ams_types.h"
#include "ams_unit_link.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_source_store.h"
#include "moonraker_api_mock.h"
#include "notice.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/held_clear_test_access.h"
#include "test_helpers/qidi_box_test_access.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsBackendQidi;
using helix::kAmsDefaultSlotColor;
using helix::QidiBoxTestAccess;
using helix::SlotInfo;
using json = nlohmann::json;

using helix::test::clear_as_the_menu_does;
using helix::test::kControllerGenericPla;
using helix::test::kStockFilasExcerpt;
using helix::test::make_controller_slot_notification;
using helix::test::QidiTmpCacheDir;
using helix::test::RecordingQidiBackend;

// Pausing to swap a spool is how a runout is recovered from, and nothing the Box is sent homes
// a homed printer.
TEST_CASE("QIDI Box load, unload and tool change refuse while printing, not while paused",
          "[ams][qidi_box][homing_guard]") {
    using Op = std::function<helix::AmsError(RecordingQidiBackend&)>;
    const Op ops[] = {[](auto& b) { return b.load_filament(2); },
                      [](auto& b) { return b.unload_filament(1); },
                      [](auto& b) { return b.change_tool(0); }};
    MockPrinter printer;
    helix::test::StartedBackend<RecordingQidiBackend> backend(&printer.api);
    QidiBoxTestAccess::set_fw_caps(backend, /*m603=*/true, /*clear_nozzle=*/false);
    fire_vars(backend, json{{"last_load_slot", "slot1"}});
    for (const auto state : {helix::PrintJobState::PRINTING, helix::PrintJobState::PAUSED}) {
        const bool runs = state == helix::PrintJobState::PAUSED;
        helix::test::set_wire_state(printer.state, state);
        for (const Op& op : ops) {
            CAPTURE(runs, &op - ops);
            backend.sent.clear();
            const helix::AmsError err = op(backend);
            CHECK(err.success() == runs);
            CHECK(backend.sent.empty() != runs);
            CHECK((err.suggestion.find("Pause the print") != std::string::npos) != runs);
        }
    }
}

TEST_CASE("QIDI Box turns the nozzle off after a load or unload that failed, not in a print",
          "[ams][qidi_box][homing_guard]") {
    using E = MoonrakerErrorType;
    using P = helix::PrintJobState;
    struct Row {
        E error;
        P state;
        bool cools;
    };
    for (const Row& row :
         {Row{E::JSON_RPC_ERROR, P::STANDBY, true}, Row{E::TIMEOUT, P::STANDBY, true},
          Row{E::JSON_RPC_ERROR, P::PRINTING, false}, Row{E::JSON_RPC_ERROR, P::PAUSED, false},
          Row{E::TIMEOUT, P::PAUSED, false}, Row{E::NOT_READY, P::STANDBY, false}}) {
        for (const bool load : {true, false}) {
            CAPTURE(static_cast<int>(row.error), static_cast<int>(row.state), load);
            MockPrinter printer;
            helix::test::StartedBackend<RecordingQidiBackend> backend(&printer.api);
            QidiBoxTestAccess::set_fw_caps(backend, /*m603=*/true, /*clear_nozzle=*/false);
            fire_vars(backend, json{{"last_load_slot", "slot1"}});
            helix::test::set_wire_state(printer.state, P::STANDBY);
            backend.hold = true;
            REQUIRE((load ? backend.load_filament(1) : backend.unload_filament(1)).success());
            CHECK(backend.load_filament(3).result == helix::AmsResult::BUSY);
            backend.sent.clear();
            helix::test::set_wire_state(printer.state, row.state);
            backend.answer_failed(row.error);
            helix::ui::UpdateQueue::instance().drain();
            std::vector<std::string> expected;
            if (row.error == E::TIMEOUT) {
                // The script may still be loading: the heat goes once Klipper is through it.
                expected.push_back("M400");
                CHECK(backend.sent == expected);
                backend.answer_ran();
                helix::ui::UpdateQueue::instance().drain();
            }
            if (row.cools) {
                expected.push_back("M104 S0");
            }
            CHECK(backend.sent == expected);
        }
    }
}

TEST_CASE("QIDI Box sends nothing of a load whose homing failed", "[ams][qidi_box][homing_guard]") {
    get_printer_state().update_from_status(
        json{{"webhooks", {{"state", "ready"}}}, {"toolhead", {{"homed_axes", ""}}}});
    helix::ui::UpdateQueue::instance().drain_until_empty();
    helix::test::StartedBackend<AmsBackendQidi> backend;
    REQUIRE(backend.load_filament(2).success());
    MoonrakerError err;
    err.type = MoonrakerErrorType::JSON_RPC_ERROR;
    err.message = "Endstop x still triggered after retract";
    backend.wire().fake_client().rpc_calls.back().error_cb(err);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(helix::test::sent_scripts(backend.wire()) == std::vector<std::string>{"G28"});
    CHECK(backend.get_current_action() == helix::AmsAction::ERROR);
}

TEST_CASE("QIDI Box only a changed tag after the first one clears a user edit", "[ams][qidi_box]") {
    QidiTmpCacheDir tmp("swap_clears");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredWired<AmsBackendQidi> harness(&api);
    auto& backend = *harness;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "qidi");
    QidiBoxTestAccess::inject_override_store(backend, std::move(store));

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    mock_printer.client.mock_db_set(
        "lane_data", "lane1",
        json{{"vendor", "Polymaker"}, {"spool_id", 42}, {"material", "PLA"}, {"color", "#FF362D"}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spool_name = "PolyLite Red";
    ovr.spoolman_id = 42;
    QidiBoxTestAccess::seed_override(backend, 0, ovr);

    // The first fingerprint is a baseline even though it disagrees with the
    // restored override: nothing was swapped, the screen just started watching.
    const json tag{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}};
    fire_vars(backend, tag);
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|18");
    CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());
    fire_vars(backend, tag); // the same spool on a later poll
    CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());

    // A different spool's tag: new ids on all three fields.
    fire_vars(backend, json{{"filament_slot0", 11}, {"color_slot0", 2}, {"vendor_slot0", 2}});
    helix::HeldClearTestAccess::pass_delay(backend);
    CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 0).has_value());
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
    const auto lane = helix::ams::lane_sources(harness.lane(0));
    CHECK_FALSE(lane.pending.has_value());
    CHECK_FALSE(lane.record.has_value());

    // The new tag's identity is what the slot shows now.
    const auto info = backend.get_slot_info(0);
    CHECK(info.material == "ABS");
    CHECK(info.brand == "eSUN");
    REQUIRE(helix::QidiBoxTestAccess::get_color(backend, 2).has_value());
    CHECK(info.color_rgb == *helix::QidiBoxTestAccess::get_color(backend, 2));
}

TEST_CASE("QIDI Box asks about an insert the ids do not vouch for, from the queue",
          "[ams][qidi_box]") {
    static int s_offered_slot = -1;
    s_offered_slot = -1;
    const auto previous = helix::set_ui_request_handler(
        helix::UiRequestKind::OfferClearAfterUnverifiedInsert,
        [](const helix::UiRequest& request) { s_offered_slot = request.slot; });
    MockPrinter mock_printer;
    helix::test::RegisteredWired<AmsBackendQidi> harness(&mock_printer.api);

    fire_vars(*harness, json{{"slot1", 0}});
    fire_vars(*harness, json{{"slot1", 1}});
    CHECK(s_offered_slot == -1);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(s_offered_slot == 1);
    helix::set_ui_request_handler(helix::UiRequestKind::OfferClearAfterUnverifiedInsert, previous);
}

TEST_CASE("QIDI Box keeps an edit through a stale poll and its own echo", "[ams][qidi_box]") {
    // execute_gcode must succeed for the echo to be expected at all, and the
    // null-API backend refuses it, so the recording subclass stands in.
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    auto& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    const json old_tag{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}};
    fire_vars(backend, old_tag);
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|18");

    // The edit resolves to fila 11 (ABS), palette row 2 (the exact 0x060606
    // entry), vendor 2 (eSUN).
    auto info = backend.get_slot_info(0);
    info.material = "ABS";
    info.brand = "eSUN";
    info.color_rgb = 0x060606u;
    helix::test::edit_slot_as_user(backend, 0, info);
    for (const char* write : {"VARIABLE=filament_slot0 VALUE=11", "VARIABLE=color_slot0 VALUE=2",
                              "VARIABLE=vendor_slot0 VALUE=2"}) {
        CAPTURE(write);
        CHECK(std::any_of(backend.sent.begin(), backend.sent.end(), [write](const std::string& g) {
            return g.find(write) != std::string::npos;
        }));
    }

    // A poll racing the SAVE_VARIABLE still reports the old ids: same spool,
    // and its tag paint must not overwrite what the user just declared.
    fire_vars(backend, old_tag);
    CHECK(backend.get_slot_info(0).material == "ABS");
    CHECK(backend.get_slot_info(0).brand == "eSUN");
    CHECK(backend.get_slot_info(0).color_rgb == 0x060606u);

    // The echo of the written ids reads as ours, not as a swap.
    fire_vars(backend, json{{"filament_slot0", 11}, {"color_slot0", 2}, {"vendor_slot0", 2}});
    CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());
}

TEST_CASE("QIDI Box clearing a slot drops the edit, its records and the linked brand",
          "[ams][qidi_box][lane]") {
    QidiTmpCacheDir tmp("clear_request");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    { // clear_slot_override takes the edit, the lane record and the stored copy
        helix::test::RegisteredWired<AmsBackendQidi> harness(&api);
        auto& backend = *harness;
        auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "qidi");
        QidiBoxTestAccess::inject_override_store(backend, std::move(store));
        QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
        fire_vars(backend, json{{"vendor_slot0", 2}});
        mock_printer.client.mock_db_set("lane_data", "lane1",
                                        json{{"vendor", "Polymaker"}, {"spool_id", 42}});

        helix::ams::FilamentSlotOverride ovr;
        ovr.brand = "Polymaker";
        ovr.spoolman_id = 42;
        QidiBoxTestAccess::seed_override(backend, 0, ovr);
        REQUIRE(backend.get_slot_info(0).brand == "eSUN");

        backend.clear_slot_override(0);

        CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 0).has_value());
        CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
        const auto lane = helix::ams::lane_sources(harness.lane(0));
        CHECK_FALSE(lane.pending.has_value());
        CHECK_FALSE(lane.record.has_value());
        // The tag paint goes too; the next parse re-states it.
        CHECK(backend.get_slot_info(0).brand.empty());
    }

    // CLEAR_SPOOL commits a blanked slot as a user edit. Nothing on this Box
    // restates a linked spool's brand or name, so the repaint has to take
    // them off.
    helix::test::RegisteredWired<RecordingQidiBackend> harness(&api);
    auto& backend = *harness;
    SpoolInfo spool;
    spool.id = 1;
    spool.vendor = "Polymaker";
    spool.filament_name = "PolyLite Red";
    helix::test::spool_states(backend, 0, spool);
    backend.repaint_slot_from_lane(0);
    REQUIRE(backend.get_slot_info(0).brand == "Polymaker");
    REQUIRE(backend.get_slot_info(0).spool_name == "PolyLite Red");

    helix::test::edit_slot_as_user(backend, 0,
                                   helix::test::funnel_cleared_copy(backend.get_slot_info(0)));

    CHECK(backend.get_slot_info(0).brand.empty());
    CHECK(backend.get_slot_info(0).spool_name.empty());
}

// Clear Spool: the Box has no clear command, so erasing what the firmware
// remembers is three bare-int SAVE_VARIABLEs (row ids start at 1, so 0
// names no row and reads as unset).

TEST_CASE("QIDI Box a cleared slot reads as no identity once the zero echo lands",
          "[ams][qidi_box]") {
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    auto& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    fire_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    REQUIRE(backend.get_slot_info(0).material == "PLA");
    REQUIRE(backend.get_slot_info(0).brand == "QIDI");
    REQUIRE(backend.get_slot_info(0).color_rgb == 0xFF362Du);

    clear_as_the_menu_does(backend, 0);
    // The request blanks the slot immediately; the Box still remembers until
    // the zero writes land.
    CHECK(backend.get_slot_info(0).material.empty());
    CHECK(backend.get_slot_info(0).brand.empty());
    CHECK(backend.get_slot_info(0).color_rgb == 0);

    // The zero writes race the polls: the next poll still carries the old ids
    // and repaints the tag.
    fire_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    REQUIRE(backend.get_slot_info(0).material == "PLA");

    // The echo: all three ids read back as unset, and the slot must not keep
    // the last paint.
    fire_vars(backend, json{{"filament_slot0", 0}, {"color_slot0", 0}, {"vendor_slot0", 0}});
    const auto shown = backend.get_slot_info(0);
    CHECK(shown.material.empty());
    CHECK(shown.brand.empty());
    CHECK(shown.color_rgb == 0);
}

TEST_CASE("QIDI Box an edit racing the clear's zero echoes survives them", "[ams][qidi_box]") {
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    auto& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    fire_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|18");

    clear_as_the_menu_does(backend, 0);

    // The user re-edits before the zero writes land: the edit stages a fresh
    // override and queues its own SAVE_VARIABLEs behind the clear's.
    auto info = backend.get_slot_info(0);
    info.material = "ABS";
    info.brand = "eSUN";
    info.color_rgb = 0x060606u;
    helix::test::edit_slot_as_user(backend, 0, info);
    REQUIRE(QidiBoxTestAccess::get_override(backend, 0).has_value());

    // A mixed echo: the clear's filament write landed, its colour and vendor
    // writes have not. Reading that as a spool swap would erase an edit the
    // user made moments ago.
    fire_vars(backend, json{{"filament_slot0", 0}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    CHECK(QidiBoxTestAccess::get_override(backend, 0).has_value());
    CHECK(backend.get_slot_info(0).material == "ABS");
}

TEST_CASE("QIDI Box clear writes the firmware zeros while a print is active", "[ams][qidi_box]") {
    MockPrinter mock_printer;
    auto& state = mock_printer.state;
    auto& api = mock_printer.api;

    helix::test::RegisteredWired<RecordingQidiBackend> harness(&api);
    auto& backend = *harness;

    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    fire_vars(backend, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    QidiBoxTestAccess::seed_override(backend, 0, ovr);
    REQUIRE(QidiBoxTestAccess::get_override(backend, 0).has_value());

    helix::test::set_wire_state(state, helix::PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(state.print_state().get_print_lifecycle() == PrintState::Printing);

    clear_as_the_menu_does(backend, 0);

    // SAVE_VARIABLE moves nothing, so the print does not hold the writes back;
    // without them the next poll repaints the old ids over the clear.
    for (const char* gcode : {"SAVE_VARIABLE VARIABLE=filament_slot0 VALUE=0",
                              "SAVE_VARIABLE VARIABLE=color_slot0 VALUE=0",
                              "SAVE_VARIABLE VARIABLE=vendor_slot0 VALUE=0"}) {
        CAPTURE(gcode);
        CHECK(std::find(backend.sent.begin(), backend.sent.end(), std::string(gcode)) !=
              backend.sent.end());
    }
    CHECK_FALSE(QidiBoxTestAccess::get_override(backend, 0).has_value());
    CHECK(backend.get_slot_info(0).material.empty());
}

TEST_CASE("QIDI Box reads a slot id stated as a number or as quoted digits", "[ams][qidi_box]") {
    // Qidi Studio writes VALUE="5"; save_variables.py evaluates the literal,
    // so the id arrives as a JSON string rather than an int.
    helix::test::RegisteredWired<RecordingQidiBackend> harness;
    QidiBoxTestAccess::apply_filas_list(*harness, kStockFilasExcerpt);
    fire_vars(*harness,
              json{{"filament_slot0", "1"}, {"color_slot0", "18"}, {"vendor_slot0", "1"}});
    CHECK(QidiBoxTestAccess::last_fingerprint(*harness, 0) == "1|18");
    CHECK(harness->get_slot_info(0).material == "PLA");
    CHECK(harness->get_slot_info(0).brand == "QIDI");
    CHECK(harness->get_slot_info(0).color_rgb == 0xFF362Du);

    // Anything that is not a row id keeps the last stated one.
    struct Row {
        const char* name;
        json stated;
        int kept;
    };
    for (const Row& row :
         {Row{"number", 5, 5}, Row{"padded digits", " 4 ", 4}, Row{"text", "PLA", 42},
          Row{"negative", -7, 42}, Row{"negative digits", "-7", 42}}) {
        INFO(row.name);
        helix::test::StartedBackend<AmsBackendQidi> backend;
        fire_vars(backend, json{{"filament_slot0", 42}, {"color_slot1", 42}});
        fire_vars(backend, json{{"filament_slot0", row.stated}, {"color_slot1", row.stated}});
        CHECK(QidiBoxTestAccess::filament_id(backend, 0) == row.kept);
        CHECK(QidiBoxTestAccess::color_id(backend, 1) == row.kept);
    }
}

TEST_CASE("QIDI Box a restart compares against the fingerprint the record carried",
          "[ams][qidi_box]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    // A record as a session running older code left it: a user override with
    // no fingerprint. Session 1 boots on it, observes the tag, and the
    // observation must persist into the record - two backends over one mock
    // DB stand in for two app lifetimes.
    helix::ams::FilamentSlotOverride saved;
    saved.brand = "Polymaker";
    saved.spoolman_id = 42;
    mock_printer.client.mock_db_set("lane_data", "lane1",
                                    helix::ams::to_lane_data_record(0, saved));
    {
        helix::test::RegisteredWired<AmsBackendQidi> session1(&api);
        QidiBoxTestAccess::apply_filas_list(*session1, kStockFilasExcerpt);
        QidiBoxTestAccess::start_load(*session1);
        REQUIRE(QidiBoxTestAccess::get_override(*session1, 0).has_value());
        fire_vars(*session1, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
        const auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
        REQUIRE(!stored.is_null());
        REQUIRE(stored.contains("helix_fingerprint"));
        CHECK(stored.at("helix_fingerprint") == "1|18");
    }

    SECTION("a swap made while the app was down clears the override") {
        helix::test::RegisteredWired<AmsBackendQidi> session2(&api);
        QidiBoxTestAccess::apply_filas_list(*session2, kStockFilasExcerpt);
        QidiBoxTestAccess::start_load(*session2);
        // The loaded record's fingerprint is the baseline, so the first frame
        // after restart is a comparison, not a first observation.
        REQUIRE(QidiBoxTestAccess::get_override(*session2, 0).has_value());
        fire_vars(*session2, json{{"filament_slot0", 11}, {"color_slot0", 2}, {"vendor_slot0", 2}});
        // A read that fails says nothing about the record; the next one decides.
        mock_printer.client.fail_next("server.database.get_item");
        helix::HeldClearTestAccess::pass_delay(*session2);
        CHECK(QidiBoxTestAccess::get_override(*session2, 0).has_value());
        helix::HeldClearTestAccess::pass_delay(*session2);
        CHECK_FALSE(QidiBoxTestAccess::get_override(*session2, 0).has_value());
        CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
        // The new tag's identity is what the slot shows.
        CHECK(session2->get_slot_info(0).material == "ABS");
        CHECK(session2->get_slot_info(0).brand == "eSUN");
    }

    SECTION("the same spool across a restart keeps the override") {
        helix::test::RegisteredWired<AmsBackendQidi> session2(&api);
        QidiBoxTestAccess::apply_filas_list(*session2, kStockFilasExcerpt);
        QidiBoxTestAccess::start_load(*session2);
        fire_vars(*session2, json{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}});
        const auto ovr = QidiBoxTestAccess::get_override(*session2, 0);
        REQUIRE(ovr.has_value());
        CHECK(ovr->brand == "Polymaker");
        CHECK(!mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
    }
}

// OrcaSlicer's Moonraker agent reads lane_data alone.
TEST_CASE("QIDI Box slots nobody edited reach lane_data", "[ams][qidi_box]") {
    MockPrinter printer;
    const auto lane1 = [&] { return printer.client.mock_db_get("lane_data", "lane1"); };
    helix::test::RegisteredWired<AmsBackendQidi> box(&printer.api);
    QidiBoxTestAccess::start_load(*box);
    const auto poll = [&](const json& vars) {
        fire_vars(*box, vars);
        QidiBoxTestAccess::poll_lane_records(*box);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };
    QidiBoxTestAccess::apply_filas_list(*box, kStockFilasExcerpt);

    poll({{"slot0", 1}, {"filament_slot0", 11}, {"color_slot0", 18}, {"vendor_slot0", 1}});
    REQUIRE(lane1().is_object());
    CHECK(lane1()["material"] == "ABS");
    CHECK(lane1()["color"] == "#FF362D");
    CHECK(lane1()["lane"] == "0");
    CHECK(lane1()["helix_firmware_copy"] == true);
    CHECK(printer.client.mock_db_get("lane_data", "lane2").is_null());

    // An id no table explains is another spool than the copy's, and a slot that empties has none.
    poll({{"filament_slot0", 99}});
    CHECK(lane1().is_null());
    poll({{"filament_slot0", 11}});
    REQUIRE(lane1().is_object());
    poll({{"slot0", 0}});
    CHECK(lane1().is_null());

    // A Box that states it is gone leaves no copy behind.
    poll({{"slot0", 1}});
    REQUIRE(lane1().is_object());
    printer.client.mock_db_set("lane_data", "other", {{"lane", "0"}, {"material", "PETG"}});
    poll({{"box_count", 0}});
    CHECK(printer.client.mock_db_get("lane_data", "other").is_object()); // another tool's
    printer.client.mock_db_set("lane_data", "other", nullptr);
    poll(json::object());
    CHECK(lane1().is_null());
    poll({{"box_count", 1}});

    // An edit is the user's record, and no poll replaces it.
    helix::ams::FilamentSlotOverride edited;
    edited.material = "ABS";
    edited.brand = "Polymaker";
    printer.client.mock_db_set("lane_data", "lane1", helix::ams::to_lane_data_record(0, edited));
    poll(json::object());
    poll({{"slot0", 1}});
    CHECK(lane1()["vendor_name"] == "Polymaker");
}

TEST_CASE("QIDI Box a copy from the last run stands until its id can be looked up",
          "[ams][qidi_box]") {
    MockPrinter printer;
    const auto lane1 = [&] { return printer.client.mock_db_get("lane_data", "lane1"); };
    printer.client.mock_db_set(
        "lane_data", "lane1",
        helix::ams::to_lane_data_record(0, helix::ams::firmware_copy_record("ABS", 0xFF362D)));
    helix::test::RegisteredWired<AmsBackendQidi> box(&printer.api);
    QidiBoxTestAccess::start_load(*box);
    const auto poll = [&] {
        QidiBoxTestAccess::poll_lane_records(*box);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };
    const int id = GENERATE(11, 99); // the table explains 11 alone
    fire_vars(*box, {{"slot0", 1}, {"filament_slot0", id}, {"color_slot0", 18}});
    poll();
    CHECK(lane1().is_object());
    QidiBoxTestAccess::apply_filas_list(*box, kStockFilasExcerpt);
    poll();
    CHECK(lane1().is_object() == (id == 11));
}

// A start opens a new lane record store, which frees the one before it. The
// tracker's baseline sink runs inline on every Baseline and Unchanged
// observation and outlives that start, so it must follow the backend's pointer
// to its store rather than hold the store: the one the last read saw is freed.
//
// The record in that window is the user's edit, put back by the refusal of a Clear Spool that
// left before the restart. Its own save waits for the new store's read, and the fingerprint a
// poll confirms must not slip past that gate through the old store.
//
// Break: bind the sink to override_store_.get() instead of override_store_.
// The sink the first read bound then names the store open_lane_record_store()
// freed, and the poll in the window writes through it: a heap-use-after-free
// under ASAN, and the freed store had read, so its gate waves the write
// through.
TEST_CASE("QIDI Box a restarted backend's fingerprint sink names no replaced store",
          "[qidi][qidi_box][store_restart]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    // No client, so a start ends at the store and its read is the mock's to hold.
    helix::test::RegisteredBackend<RecordingQidiBackend> harness(&api, nullptr);
    auto& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    // The Box's ids for the slot, as on_started()'s bootstrap query brings them.
    const auto poll = [&backend](const json& variables) {
        const json status = helix::save_variables_frame(variables);
        QidiBoxTestAccess::apply_query(backend, json{{"result", {{"status", status}}}});
    };
    const json tag{{"filament_slot0", 1}, {"color_slot0", 18}, {"vendor_slot0", 1}};

    // The first start reads its store, and that read binds the sink.
    QidiBoxTestAccess::start_load(backend);
    poll(tag);
    REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "1|18");

    const auto recorded = [&] { return QidiBoxTestAccess::get_override(backend, 0).has_value(); };
    SlotInfo edited = backend.get_slot_info(0);
    edited.spool_name = "Shelf";
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), edited).success());
    backend.hold = true;
    clear_as_the_menu_does(backend, 0);
    backend.hold = false;
    REQUIRE_FALSE(recorded());
    REQUIRE(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());

    // A restart frees that store and opens another, whose first read is held.
    // This window is where a sink holding the old store would write through it.
    mock_printer.client.defer_next("server.database.get_item");
    QidiBoxTestAccess::start_load(backend);
    REQUIRE_FALSE(backend.lane_records_ready());
    backend.answer_failed();
    REQUIRE(recorded());

    // The Box still states the ids the baseline holds: the same spool again.
    // The new store has not read, so the gate that refused the record's own
    // save refuses this fingerprint too, and nothing reaches the database.
    poll(tag);
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());

    // The read lands. The same poll now persists, through the new store.
    mock_printer.client.fire_deferred("server.database.get_item");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(backend.lane_records_ready());
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), edited).success());
    CHECK_FALSE(
        mock_printer.client.mock_db_get("lane_data", "lane1").contains("helix_fingerprint"));
    poll(tag);
    const auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
    REQUIRE(stored.contains("helix_fingerprint"));
    CHECK(stored.at("helix_fingerprint") == "1|18");
}

TEST_CASE("QIDI Box explains an unavailable eject", "[ams][qidi_box]") {
    helix::test::StartedBackend<AmsBackendQidi> backend;
    fire_vars(backend, json{{"slot0", 0}, {"slot1", 1}});

    QidiBoxTestAccess::set_force_move(backend, false);
    REQUIRE_FALSE(backend.supports_lane_eject());
    CHECK_FALSE(backend.eject_unavailable_reason(1).empty());
    // An empty lane has nothing to eject, so there is nothing to explain.
    CHECK(backend.eject_unavailable_reason(0).empty());

    QidiBoxTestAccess::set_force_move(backend, true);
    REQUIRE(backend.supports_lane_eject());
    CHECK(backend.eject_unavailable_reason(1).empty());
}

TEST_CASE("QIDI Box paints a slot from stated ids, colour lists and controller info",
          "[ams][qidi_box][qidi_string_ids]") {
    { // no filament list: the colour list spells the colour itself
        helix::test::StartedBackend<AmsBackendQidi> backend;
        fire_vars(backend, json{{"color_slot0", json::array({"228332"})}});
        CHECK(backend.get_slot_info(0).color_rgb == 0x228332u);
        fire_vars(backend, json{{"color_slot0", json::array({"#fafafa"})}});
        CHECK(backend.get_slot_info(0).color_rgb == 0xFAFAFAu);
        // An empty list states no colour, the same as a zero row id.
        helix::test::StartedBackend<AmsBackendQidi> zero_row;
        fire_vars(zero_row, json{{"color_slot0", 0}});
        fire_vars(backend, json{{"color_slot0", json::array()}});
        CHECK(backend.get_slot_info(0).color_rgb == zero_row.get_slot_info(0).color_rgb);
        CHECK(backend.get_slot_info(0).color_rgb != 0xFAFAFAu);
    }

    const json stated{{"filament_slot1", "QFA90"}, {"color_slot1", json::array({"228332"})}};
    for (const bool together : {true, false}) {
        CAPTURE(together);
        helix::test::StartedBackend<AmsBackendQidi> backend;
        QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
        json info = make_controller_slot_notification(0, 1, kControllerGenericPla);
        if (together) {
            info["save_variables"] = json{{"variables", stated}};
        } else {
            fire_vars(backend, stated);
            CHECK(backend.get_slot_info(1).material.empty());
        }
        backend.fire_status(info);
        const auto s = backend.get_slot_info(1);
        CHECK(s.material == "PLA");
        CHECK(s.brand == "Generic");
        CHECK(s.color_rgb == 0x228332u);
        CHECK(s.nozzle_temp_min == 190);
        CHECK(s.nozzle_temp_max == 240);

        // Subscription updates carry only the keys that changed.
        backend.fire_status(make_controller_slot_notification(0, 1, json{{"max_temp", 230}}));
        CHECK(backend.get_slot_info(1).material == "PLA");
        CHECK(backend.get_slot_info(1).brand == "Generic");
        CHECK(backend.get_slot_info(1).nozzle_temp_max == 230);

        // A new id lands before the controller restates the slot: the old
        // product's info paints nothing.
        fire_vars(backend, json{{"filament_slot1", "QFL30"}});
        CHECK(backend.get_slot_info(1).material.empty());
        CHECK(backend.get_slot_info(1).brand.empty());
        backend.fire_status(make_controller_slot_notification(
            0, 1,
            json{{"filament_id", "QFL30"}, {"filament_type", "PLA"}, {"vendor_str", "Bambu"}}));
        CHECK(backend.get_slot_info(1).material == "PLA");
        CHECK(backend.get_slot_info(1).brand == "Bambu");
    }

    // A numeric id keeps the Box's own tables over the controller's info.
    helix::test::StartedBackend<AmsBackendQidi> backend;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    json status = make_controller_slot_notification(0, 0, kControllerGenericPla);
    status["save_variables"] =
        json{{"variables", json{{"filament_slot0", 11}, {"color_slot0", 18}, {"vendor_slot0", 2}}}};
    backend.fire_status(status);
    CHECK(backend.get_slot_info(0).material == "ABS");
    CHECK(backend.get_slot_info(0).brand == "eSUN");
    CHECK(backend.get_slot_info(0).color_rgb == 0xFF362Du);
}

TEST_CASE("QIDI Box string ids swap-check a slot by id, colour and material",
          "[ams][qidi_box][qidi_string_ids]") {
    MockPrinter mock_printer;
    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    const json white_list = json::array({"FAFAFA"});
    const json string_tag{{"filament_slot0", "QFA90"}, {"color_slot0", json::array({"228332"})}};
    // QFA90 restated over fila row 1 (PLA), palette row 1 (#FAFAFA).
    const json row_ids{{"filament_slot0", 1}, {"color_slot0", 1}};
    const json restated{{"filament_slot0", "QFA90"}, {"color_slot0", white_list}};
    const auto controller = [](auto& b, int slot, const char* id, const char* type) {
        b.fire_status(make_controller_slot_notification(
            0, slot, json{{"filament_id", id}, {"filament_type", type}}));
    };
    const auto kept = [](auto& b) { return QidiBoxTestAccess::get_override(b, 0).has_value(); };

    { // the same tag keeps the edit, another product id clears it
        helix::test::RegisteredWired<AmsBackendQidi> harness(&mock_printer.api);
        auto& backend = *harness;
        backend.fire_status(make_controller_slot_notification(0, 0, kControllerGenericPla));
        controller(backend, 3, "QFB10", "ABS");
        QidiBoxTestAccess::seed_override(backend, 0, ovr);
        fire_vars(backend, string_tag);
        REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "QFA90|#228332");
        fire_vars(backend, string_tag);
        REQUIRE(kept(backend));
        fire_vars(backend,
                  json{{"filament_slot0", "QFB10"}, {"color_slot0", json::array({"228332"})}});
        CHECK(QidiBoxTestAccess::last_fingerprint(backend, 0) == "QFB10|#228332");
        helix::HeldClearTestAccess::pass_delay(backend);
        CHECK_FALSE(kept(backend));
    }
    { // our own edit's writes landing one at a time are not a swap
        helix::test::RegisteredWired<RecordingQidiBackend> harness;
        auto& backend = *harness;
        QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
        backend.fire_status(make_controller_slot_notification(0, 0, kControllerGenericPla));
        fire_vars(backend, string_tag);
        auto info = backend.get_slot_info(0);
        info.material = "ABS";
        info.brand = "eSUN";
        info.color_rgb = 0x060606u;
        helix::test::edit_slot_as_user(backend, 0, info);
        REQUIRE(kept(backend));
        fire_vars(backend, json{{"filament_slot0", 11}, {"color_slot0", json::array({"228332"})}});
        CHECK(kept(backend));
        fire_vars(backend, json{{"filament_slot0", 11}, {"color_slot0", 2}});
        CHECK(kept(backend));
        CHECK(backend.get_slot_info(0).material == "ABS");
    }
    { // row ids restated as a described product id keep it; another material does not
        helix::test::RegisteredWired<AmsBackendQidi> harness(&mock_printer.api);
        auto& backend = *harness;
        QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
        controller(backend, 3, "QFA90", "PLA");
        QidiBoxTestAccess::seed_override(backend, 0, ovr);
        fire_vars(backend, row_ids);
        fire_vars(backend, restated);
        REQUIRE(QidiBoxTestAccess::last_fingerprint(backend, 0) == "QFA90|#FAFAFA");
        CHECK(kept(backend));
        controller(backend, 3, "QFB10", "ABS");
        fire_vars(backend, json{{"filament_slot0", "QFB10"}, {"color_slot0", white_list}});
        helix::HeldClearTestAccess::pass_delay(backend);
        CHECK_FALSE(kept(backend));
    }
    // A product id nothing has described defers the check to its description.
    for (const bool same_material : {true, false}) {
        CAPTURE(same_material);
        helix::test::RegisteredWired<AmsBackendQidi> harness(&mock_printer.api);
        auto& backend = *harness;
        QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
        QidiBoxTestAccess::seed_override(backend, 0, ovr);
        fire_vars(backend, row_ids);
        fire_vars(backend, restated);
        CHECK(kept(backend));
        controller(backend, 0, "QFA90", same_material ? "PLA" : "PETG");
        CHECK(QidiBoxTestAccess::last_fingerprint(backend, 0) == "QFA90|#FAFAFA");
        helix::HeldClearTestAccess::pass_delay(backend);
        CHECK(kept(backend) == same_material);
    }
    // A type-only delta names no id, so it must not re-pair QFA90.
    helix::test::RegisteredWired<AmsBackendQidi> harness(&mock_printer.api);
    auto& backend = *harness;
    QidiBoxTestAccess::apply_filas_list(backend, kStockFilasExcerpt);
    controller(backend, 3, " QFA90 ", "PLA");
    backend.fire_status(make_controller_slot_notification(0, 3, json{{"filament_type", "PETG"}}));
    QidiBoxTestAccess::seed_override(backend, 0, ovr);
    fire_vars(backend, row_ids);
    fire_vars(backend, restated);
    CHECK(QidiBoxTestAccess::last_fingerprint(backend, 0) == "QFA90|#FAFAFA");
    CHECK(kept(backend));
}

namespace {

/// A QIDI box whose unit reports its link: the gate it runs (print-active only)
/// still asks it.
class LinkedQidi : public RecordingQidiBackend, public helix::IUnitLink {
  public:
    using RecordingQidiBackend::RecordingQidiBackend;
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::IUnitLink>()) {
            return static_cast<helix::IUnitLink*>(this);
        }
        return RecordingQidiBackend::capability(tag);
    }
    [[nodiscard]] helix::AmsError link_refusal() const override {
        return offline ? helix::AmsErrorHelper::unit_offline("test unit offline")
                       : helix::AmsErrorHelper::success();
    }
    bool offline = false;
};

} // namespace

TEST_CASE("QIDI filament ops refuse while the unit reports no link", "[ams][qidi_box][2240]") {
    helix::test::StartedBackend<LinkedQidi> qidi;
    QidiBoxTestAccess::set_fw_caps(qidi, /*m603=*/true, /*clear_nozzle=*/false);

    qidi.offline = true;
    CHECK(qidi.load_filament(2).result == helix::AmsResult::NOT_CONNECTED);
    CHECK(qidi.sent.empty());

    qidi.offline = false;
    CHECK(qidi.load_filament(2).success());
    CHECK_FALSE(qidi.sent.empty());
}
