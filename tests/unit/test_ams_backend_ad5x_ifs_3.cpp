// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_insert_notice.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ad5x_ifs_test_fixtures.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/unique_temp_dir.h"
#include "../test_helpers/update_queue_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_state.h"
#include "ams_step_operation.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/http_executor.h"
#include "filament_database.h"
#include "filament_op_router.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "filament_variants.h"
#include "lane_resolver.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "moonraker_api_mock.h"
#include "printer_state.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/scoped_language.h"
#include "test_helpers/seeded_override.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::Ad5xIfsTestAccess;
using helix::AmsAction;
using helix::AmsBackendAd5xIfs;
using helix::AmsBackendAfc;
using helix::SlotStatus;

using helix::test::json;
using helix::test::make_head_sensor;
using helix::test::make_motion_sensor;
using helix::test::make_port_sensor;
using helix::test::make_save_variables;
using helix::test::make_zmod_head_sensor;
using helix::test::make_zmod_motion_sensor;
using helix::test::RegisteredAd5xIfs;
using helix::test::standard_variables;
using helix::test::WiredAd5xIfs;
using json = nlohmann::json;

// parse_save_variables does not read color/type from <prefix>_colors /
// <prefix>_types, nor infer port_presence from color emptiness: CHANGE_ZCOLOR /
// GET_ZCOLOR are the sole color/type source (lessWaste/bambufy save_variables
// don't reflect zmod's authoritative state).

// can_unload_from_toolhead — #995: active slot stays unloadable after runout
//
// A filament runout clears the head sensor, dropping the display status of the
// firmware's active slot below LOADED. Unload is exactly the recovery the user
// needs at that moment, so the action gate is decoupled from the head-sensor-
// derived display status: the active slot stays unloadable while the spool
// still renders empty/available.

// Unload follows the seat and the head switch, not the slot's display status: a
// run-out lane draws empty and stays unloadable, and filament at the head stays
// removable after the firmware drops its active slot (#995).
TEST_CASE("AD5X IFS can_unload_from_toolhead follows the seat and the head", "[ams][ad5x_ifs]") {
    struct Row {
        const char* name;
        int tool;                 // less_waste_current_tool
        std::optional<bool> port; // lane 1's sensor, nullopt = none (native ZMOD)
        bool head;
        bool loaded_first;
        bool can_unload_slot0;
    };
    const Row rows[] = {
        {"loaded", 0, true, true, false, true},
        {"ran out after a load", 0, false, false, true, true},
        {"ran out, no port sensors", 0, std::nullopt, false, false, true},
        {"no active slot, filament at the head", -1, std::nullopt, true, false, true},
        {"no active slot, head empty", -1, std::nullopt, false, false, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredWired<AmsBackendAd5xIfs> reg;
        auto& backend = *reg;
        Ad5xIfsTestAccess::set_has_ifs_vars(backend, true);
        const auto frame = [&row](std::optional<bool> port, bool head) {
            json vars = standard_variables();
            vars["less_waste_current_tool"] = row.tool;
            json status = make_save_variables(vars);
            status.update(make_head_sensor(head));
            if (port) {
                status.update(make_port_sensor(1, *port));
            }
            return status;
        };
        if (row.loaded_first) {
            backend.fire_status(frame(true, true));
        }
        backend.fire_status(frame(row.port, row.head));

        CHECK(backend.get_system_info().current_slot == (row.tool < 0 ? -1 : 0));
        CHECK(Ad5xIfsTestAccess::head_filament(backend) == row.head);
        CHECK((backend.get_slot_info(0).status == SlotStatus::LOADED) ==
              (row.head && row.tool == 0));
        CHECK(backend.can_unload_from_toolhead(0) == row.can_unload_slot0);
        CHECK_FALSE(backend.can_unload_from_toolhead(-1));
        if (row.tool == 0) {
            CHECK_FALSE(backend.can_unload_from_toolhead(AmsBackendAd5xIfs::kDefaultPorts));
            CHECK_FALSE(backend.can_unload_from_toolhead(2));
        }
    }
}

// IFS_STATUS Chan as seated-channel authority (2026-06-15 plan)
//
// zmod's IFS_STATUS macro emits one clean-JSON line via respond_info carrying
// the current engaged port in "Chan" (1-based, 0 = none). Unlike the
// GET_ZCOLOR "Extruder:" feed line — which reads "None (N)" while loaded-idle —
// Chan persists at the seated port. apply_zcolor_result must derive
// active_tool_/current_slot from it even on prompt-fallback (old zmod where
// GET_ZCOLOR degrades to a dialog).

// Which lane is seated. FFMInfo.channel (the file's record of the seat) outranks
// IFS_STATUS Chan, which also tracks a lane the zmod COLOR menu selected or an
// eject engaged; a Chan or channel naming an empty lane, or contradicted by an
// empty head switch, is not adopted. The motion sensor reads empty while idle, so
// it never unseats. After a power cycle (Chan=0) the remembered lane stands in
// (#1065).
TEST_CASE("AD5X IFS seats the lane the evidence points at", "[ams][ad5x_ifs][1065]") {
    enum class Do { Head, Switch, Motion, Ffm, Saved, Ifs, PromptIfs, File };
    struct Step {
        Do what;
        int value;
        std::vector<bool> ports = {}; // Ifs only; empty = the frame has no Ports
    };
    enum class Unload {
        Routed,    // the router sends only the seated lane to a hot unload
        Offered,   // only the seated lane can unload from the toolhead
        NotLane3,  // nothing seated: lane 3 offers no unload
        Unchecked, //
    };
    const std::vector<bool> all{true, true, true, true};
    struct Row {
        const char* name;
        bool tool_map; // identity map; native ZMOD has none
        std::vector<Step> steps;
        int current;
        int seated; // -1 = not checked
        Unload unload;
    };
    const Row rows[] = {
        {"Chan over Extruder: None", true, {{Do::Head, 1}, {Do::Ifs, 4}}, 3, 4, Unload::Offered},
        {"a cold lane's eject",
         true,
         {{Do::Head, 1}, {Do::Ifs, 2, all}, {Do::Ifs, 1, {false, true, true, true}}},
         1,
         2,
         Unload::Routed},
        {"a menu selection moves only Chan",
         true,
         {{Do::Head, 1}, {Do::Ffm, 2}, {Do::Ifs, 2, all}, {Do::Ifs, 3, all}},
         1,
         2,
         Unload::Routed},
        {"the file's channel moves past a stale Chan",
         true,
         {{Do::Head, 1}, {Do::Ffm, 2}, {Do::Ifs, 2, all}, {Do::Ffm, 1}, {Do::Ifs, 3, all}},
         0,
         1,
         Unload::Routed},
        {"the file alone", true, {{Do::Head, 1}, {Do::File, 2}}, 1, 2, Unload::Routed},
        {"sticky channel, head switch empty",
         true,
         {{Do::Switch, 0}, {Do::Ffm, 3}, {Do::Ifs, 3, {true, true, false, true}}},
         -1,
         0,
         Unload::NotLane3},
        {"file channel, head switch empty",
         true,
         {{Do::Switch, 0}, {Do::File, 3}},
         -1,
         0,
         Unload::NotLane3},
        {"motion reads empty while idle",
         true,
         {{Do::Switch, 1}, {Do::Ffm, 2}, {Do::Ifs, 2, all}, {Do::Motion, 0}, {Do::Ifs, 2, all}},
         1,
         2,
         Unload::Offered},
        {"firmware with no switch",
         true,
         {{Do::Motion, 0}, {Do::Ffm, 3}, {Do::Ifs, 3, all}},
         2,
         3,
         Unload::Offered},
        {"power cycle restores the remembered lane",
         true,
         {{Do::Saved, 1}, {Do::Head, 1}, {Do::Ifs, 0, all}},
         1,
         -1,
         Unload::Routed},
        {"the remembered lane is now empty",
         true,
         {{Do::Saved, 1}, {Do::Head, 1}, {Do::Ifs, 0, {true, false, true, true}}},
         -1,
         -1,
         Unload::Unchecked},
        {"a prompt reply still carries Chan",
         true,
         {{Do::Head, 1}, {Do::PromptIfs, 4}},
         3,
         4,
         Unload::Unchecked},
        {"native ZMOD, no tool map",
         false,
         {{Do::Switch, 1}, {Do::Ifs, 1, {true, true, false, true}}},
         0,
         1,
         Unload::Unchecked},
        {"Chan=0 clears it",
         false,
         {{Do::Switch, 1}, {Do::Ifs, 1, {true, true, false, true}}, {Do::Ifs, 0}},
         -1,
         -1,
         Unload::Unchecked},
        // The file's channel lags a load into another lane by one poll.
        {"file channel at an empty lane",
         false,
         {{Do::Ffm, 4}, {Do::Ifs, 3, {true, true, true, false}}},
         2,
         3,
         Unload::Unchecked},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredWired<AmsBackendAd5xIfs> reg;
        auto& backend = *reg;
        for (int i = 0; row.tool_map && i < 4; ++i) {
            REQUIRE(backend.set_tool_mapping(i, i).success());
        }
        for (const Step& step : row.steps) {
            switch (step.what) {
            case Do::Head:
                Ad5xIfsTestAccess::set_head_filament(backend, step.value != 0);
                break;
            case Do::Switch:
                backend.fire_status(make_head_sensor(step.value != 0));
                break;
            case Do::Motion:
                backend.fire_status(make_motion_sensor(step.value != 0));
                break;
            case Do::Ffm:
                Ad5xIfsTestAccess::set_ffm_channel(backend, step.value);
                break;
            case Do::Saved:
                Ad5xIfsTestAccess::set_persisted_seated_slot(backend, step.value);
                break;
            case Do::File:
                Ad5xIfsTestAccess::parse_adventurer_json(
                    backend, json{{"FFMInfo", {{"channel", step.value}}}}.dump());
                CHECK(Ad5xIfsTestAccess::ffm_channel(backend) == step.value);
                break;
            case Do::Ifs:
            case Do::PromptIfs: {
                AmsBackendAd5xIfs::ZColorSilentResult r;
                r.saw_valid_response = true;
                r.is_prompt_fallback = step.what == Do::PromptIfs;
                r.ifs_active = !r.is_prompt_fallback && (step.value != 0 || !step.ports.empty());
                r.ifs_chan = step.value;
                if (!step.ports.empty()) {
                    r.ifs_ports = step.ports;
                }
                Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
                break;
            }
            }
        }
        CHECK(backend.get_system_info().current_slot == row.current);
        if (row.seated >= 0) {
            CHECK(Ad5xIfsTestAccess::seated_chan(backend) == row.seated);
        }
        if (row.unload == Unload::NotLane3) {
            CHECK_FALSE(backend.can_unload_from_toolhead(2));
        }
        for (int i = 0; i < 4; ++i) {
            CAPTURE(i);
            if (row.unload == Unload::Routed) {
                CHECK(backend.slot_unloads_to_toolhead(i, /*loaded_hint=*/true) ==
                      (i == row.current));
            } else if (row.unload == Unload::Offered) {
                CHECK(backend.can_unload_from_toolhead(i) == (i == row.current));
            }
        }
        if (std::string(row.name) == "native ZMOD, no tool map") {
            CHECK_FALSE(Ad5xIfsTestAccess::has_ifs_vars(backend));
            CHECK(backend.slot_is_actively_loaded(0));
            CHECK_FALSE(backend.slot_is_actively_loaded(1));
        }
    }
}

TEST_CASE_METHOD(WiredAd5xIfs,
                 "AD5X IFS eject clears a stale seated pointer at the ejected lane (#1065 row 28)",
                 "[ams][ad5x_ifs][1065]") {
    // Belt-and-suspenders: when a stale seated pointer (seated_chan_ / ffm_channel_)
    // targets the just-ejected lane, eject must zero BOTH so the Unload affordance
    // dies at once instead of persisting until the next head-gated poll.
    REQUIRE(backend.set_tool_mapping(0, 0).success());
    REQUIRE(backend.set_tool_mapping(1, 1).success());
    REQUIRE(backend.set_tool_mapping(2, 2).success());
    REQUIRE(backend.set_tool_mapping(3, 3).success());

    // Seat lane 2 (channel 2) via a corroborated poll.
    backend.fire_status(make_head_sensor(true));
    Ad5xIfsTestAccess::set_ffm_channel(backend, 2);
    AmsBackendAd5xIfs::ZColorSilentResult loaded;
    loaded.saw_valid_response = true;
    loaded.ifs_active = true;
    loaded.ifs_chan = 2;
    loaded.ifs_ports = std::vector<bool>{true, true, true, true};
    Ad5xIfsTestAccess::apply_zcolor_result(backend, loaded);
    REQUIRE(Ad5xIfsTestAccess::seated_chan(backend) == 2);
    REQUIRE(Ad5xIfsTestAccess::ffm_channel(backend) == 2);
    REQUIRE(backend.get_system_info().current_slot == 1);

    // Ejecting a DIFFERENT lane (0) leaves the seated pointer untouched.
    CHECK_FALSE(Ad5xIfsTestAccess::clear_seated_if_ejected(backend, 0));
    CHECK(Ad5xIfsTestAccess::seated_chan(backend) == 2);
    CHECK(backend.get_system_info().current_slot == 1);

    // Ejecting the FFMInfo-pointed lane (1 -> channel 2) zeroes both and recomputes.
    CHECK(Ad5xIfsTestAccess::clear_seated_if_ejected(backend, 1));
    CHECK(Ad5xIfsTestAccess::seated_chan(backend) == 0);
    CHECK(Ad5xIfsTestAccess::ffm_channel(backend) == 0);
    CHECK(backend.get_system_info().current_slot == -1);
}

// Native ZMOD pushes no head sensor under the stock names, so head-loaded comes
// from GET_ZCOLOR's "Extruder:" line. "None" clears it only once the lane is
// gone too: some firmware says None after a runout with filament still seated
// (#995). The context menu offers Load unless the router would unload hot.
TEST_CASE("AD5X IFS derives head-loaded from the GET_ZCOLOR Extruder line",
          "[ams][ad5x][ifs][1065]") {
    struct Frame {
        bool summary;            // the "Extruder:" line was in the reply
        std::optional<int> slot; // nullopt = "None"
        bool lane1;              // Ports[0]
    };
    struct Row {
        const char* name;
        std::vector<Frame> frames;
        bool loaded;
    };
    const Frame seated{true, 0, true};
    const Row rows[] = {
        {"cold-seated lane", {{true, std::nullopt, true}}, false},
        {"Extruder names the lane", {seated}, true},
        {"None with the lane gone", {seated, {true, std::nullopt, false}}, false},
        {"None with the lane present", {seated, {true, std::nullopt, true}}, true},
        {"a reply without the line", {seated, {false, std::nullopt, true}}, true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendAd5xIfs> reg(nullptr, nullptr);
        AmsBackendAd5xIfs& backend = *reg;
        REQUIRE(backend.set_tool_mapping(0, 0).success());
        for (const auto& frame : row.frames) {
            AmsBackendAd5xIfs::ZColorSilentResult r;
            r.saw_valid_response = true;
            r.saw_silent_content = frame.summary;
            r.saw_extruder_summary = frame.summary;
            r.ifs_active = frame.summary;
            r.extruder_slot = frame.slot;
            r.ifs_chan = 1;
            r.ifs_ports = std::vector<bool>{frame.lane1, false, false, false};
            Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
        }
        CHECK(Ad5xIfsTestAccess::head_filament(backend) == row.loaded);
        CHECK(backend.get_system_info().filament_loaded == row.loaded);
        CHECK(backend.is_filament_loaded() == row.loaded);
        CHECK((backend.get_slot_info(0).status == SlotStatus::LOADED) == row.loaded);
        CHECK(backend.slot_unloads_to_toolhead(0, /*loaded_hint=*/true) == row.loaded);
    }

    // Other backends hand the menu's hint back unchanged.
    AmsBackendAfc afc(nullptr, nullptr);
    CHECK(afc.slot_unloads_to_toolhead(0, /*loaded_hint=*/true));
    CHECK_FALSE(afc.slot_unloads_to_toolhead(0, /*loaded_hint=*/false));
}

TEST_CASE("AD5X IFS reads the head from native Z-Mod's sensor objects", "[ams][ad5x][ifs][1065]") {
    // At boot Moonraker can hand back the stock object as an empty {} beside the
    // live zmod one.
    json boot = make_zmod_head_sensor(true);
    boot["filament_switch_sensor head_switch_sensor"] = json::object();
    struct Row {
        const char* name;
        json made;
        json clear;
    };
    const Row rows[] = {
        {"switch", make_zmod_head_sensor(true), make_zmod_head_sensor(false)},
        {"motion", make_zmod_motion_sensor(true), make_zmod_motion_sensor(false)},
        {"empty stock object beside it", boot, make_zmod_head_sensor(false)},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredWired<AmsBackendAd5xIfs> reg;
        auto& backend = *reg;
        REQUIRE_FALSE(Ad5xIfsTestAccess::head_filament(backend));
        backend.fire_status(row.made);
        CHECK(Ad5xIfsTestAccess::head_filament(backend));
        backend.fire_status(row.clear);
        CHECK_FALSE(Ad5xIfsTestAccess::head_filament(backend));
    }
}

TEST_CASE_METHOD(RegisteredAd5xIfs,
                 "AD5X IFS remembers the seated lane on load and forgets it on unload (#1065)",
                 "[ams][ad5x_ifs]") {
    // The persisted marker is written when a load seats a channel (Chan>0 with the
    // lane present) and cleared when an unload empties the head (Chan==0, head off).
    REQUIRE(backend.set_tool_mapping(2, 2).success()); // tool 2 -> port 3

    // Load channel 3 (slot 2): head rises, Chan=3, port 3 present.
    Ad5xIfsTestAccess::set_head_filament(backend, true);
    AmsBackendAd5xIfs::ZColorSilentResult loaded;
    loaded.saw_valid_response = true;
    loaded.ifs_active = true;
    loaded.ifs_chan = 3;
    loaded.ifs_ports = std::vector<bool>{false, false, true, false};
    Ad5xIfsTestAccess::apply_zcolor_result(backend, loaded);
    CHECK(Ad5xIfsTestAccess::persisted_seated_slot(backend) == std::optional<int>(2));

    // Unload: head drops, Chan back to 0 -> forget the remembered lane.
    Ad5xIfsTestAccess::set_head_filament(backend, false);
    AmsBackendAd5xIfs::ZColorSilentResult unloaded;
    unloaded.saw_valid_response = true;
    unloaded.ifs_active = true;
    unloaded.ifs_chan = 0;
    unloaded.ifs_ports = std::vector<bool>{false, false, false, false};
    Ad5xIfsTestAccess::apply_zcolor_result(backend, unloaded);
    CHECK_FALSE(Ad5xIfsTestAccess::persisted_seated_slot(backend).has_value());
}

// A prompt reply latches GET_ZCOLOR SILENT off, unless a silent reply already
// confirmed it: then the prompt is the user's own COLOR menu (#981).
TEST_CASE("AD5X IFS a prompt reply latches SILENT off only before it is confirmed",
          "[ams][ad5x_ifs]") {
    const bool confirmed = GENERATE(false, true);
    CAPTURE(confirmed);
    helix::test::RegisteredBackend<AmsBackendAd5xIfs> reg(nullptr, nullptr);
    AmsBackendAd5xIfs& backend = *reg;
    REQUIRE(Ad5xIfsTestAccess::zcolor_silent_supported(backend));
    if (confirmed) {
        AmsBackendAd5xIfs::ZColorSilentResult ok;
        ok.saw_valid_response = true;
        ok.saw_silent_content = true;
        ok.ifs_active = true;
        ok.slots[0] = AmsBackendAd5xIfs::ZColorSlot{"PLA", "FFFFFF"};
        Ad5xIfsTestAccess::apply_zcolor_result(backend, ok);
    }
    AmsBackendAd5xIfs::ZColorSilentResult prompt;
    prompt.is_prompt_fallback = true;
    Ad5xIfsTestAccess::apply_zcolor_result(backend, prompt);
    CHECK(Ad5xIfsTestAccess::zcolor_silent_supported(backend) == confirmed);
}

TEST_CASE_METHOD(WiredAd5xIfs,
                 "AD5X IFS phase: head drop during unload advances past HEATING (no heat event)",
                 "[ams][ad5x_ifs][phase]") {
    // _IFS_REMOVE_CURRENT_PRUTOK runs with BYPASS_TEMPERATURE_CHECK and sends no
    // preheat, so the nozzle never reaches target and reached_target_once stays
    // false -> stuck in HEATING forever (only the 300s timeout recovered). A head
    // drop physically proves the cut/retract started, so it must mark
    // reached_target_once and advance the phase past HEATING.
    Ad5xIfsTestAccess::set_head_filament(backend, true);
    Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/true);
    REQUIRE(backend.get_current_action() == AmsAction::HEATING);

    // No temp ever reaches target. Head sensor drops (cut underway).
    backend.fire_status(make_head_sensor(false));

    // Must have advanced past HEATING despite never seeing a heat event.
    REQUIRE(backend.get_current_action() == AmsAction::UNLOADING);
}

TEST_CASE_METHOD(RegisteredAd5xIfs,
                 "AD5X IFS apply_zcolor_result writes presence, colour and material",
                 "[ams][ad5x_ifs]") {
    AmsBackendAd5xIfs::ZColorSilentResult r;
    r.saw_valid_response = true;
    r.ifs_active = true;
    r.current_channel = 1;
    r.slots[0] = AmsBackendAd5xIfs::ZColorSlot{"PETG", "00FF00"};
    r.slots[1] = AmsBackendAd5xIfs::ZColorSlot{"PLA", "2750E0"};
    // slots 2 and 3 left empty: they read as not present

    Ad5xIfsTestAccess::apply_zcolor_result(backend, r);

    CHECK(Ad5xIfsTestAccess::port_presence(backend, 0));
    CHECK(Ad5xIfsTestAccess::port_presence(backend, 1));
    CHECK_FALSE(Ad5xIfsTestAccess::port_presence(backend, 2));
    CHECK_FALSE(Ad5xIfsTestAccess::port_presence(backend, 3));
    // build_colors/build_types are the comma-separated _IFS_VARS payloads
    CHECK(Ad5xIfsTestAccess::build_colors(backend).find("00FF00") != std::string::npos);
    CHECK(Ad5xIfsTestAccess::build_types(backend).find("PETG") != std::string::npos);
}

// A response that carries nothing usable leaves what the slot already holds: a
// transient one with no slot or summary line keeps presence, and an old-format
// zmod response (slot lines without /HEX) updates presence but keeps the colour.
TEST_CASE("AD5X IFS apply_zcolor_result does not overwrite with what a response lacks",
          "[ams][ad5x_ifs]") {
    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(nullptr, nullptr);
    AmsBackendAd5xIfs& backend = *backend_reg;
    AmsBackendAd5xIfs::ZColorSilentResult seed;
    seed.saw_valid_response = true;
    seed.slots[0] = AmsBackendAd5xIfs::ZColorSlot{"PLA", "FF0000"};
    Ad5xIfsTestAccess::apply_zcolor_result(backend, seed);
    REQUIRE(Ad5xIfsTestAccess::port_presence(backend, 0));
    REQUIRE(Ad5xIfsTestAccess::build_colors(backend).find("FF0000") != std::string::npos);

    SECTION("a response with no valid content") {
        Ad5xIfsTestAccess::apply_zcolor_result(backend, AmsBackendAd5xIfs::ZColorSilentResult{});
        CHECK(Ad5xIfsTestAccess::port_presence(backend, 0));
    }
    SECTION("an old-format response with no hex") {
        AmsBackendAd5xIfs::ZColorSilentResult old_fmt;
        old_fmt.saw_valid_response = true;
        old_fmt.is_old_format = true;
        old_fmt.slots[0] = AmsBackendAd5xIfs::ZColorSlot{"PLA", ""};
        Ad5xIfsTestAccess::apply_zcolor_result(backend, old_fmt);
        CHECK(Ad5xIfsTestAccess::build_colors(backend).find("FF0000") != std::string::npos);
        CHECK(Ad5xIfsTestAccess::port_presence(backend, 0));
    }
}

// Stock ZMOD has no <prefix>_current_tool, so GET_ZCOLOR's extruder slot names
// the active tool; with a plugin, save_variables owns it.
TEST_CASE("AD5X IFS takes the active tool from the extruder slot without a plugin",
          "[ams][ad5x_ifs]") {
    struct Row {
        const char* name;
        bool plugin;
        bool unmap_t0;
        std::vector<std::optional<int>> frames; // each reply's extruder slot
        int active;
    };
    const Row rows[] = {
        {"named", false, false, {2}, 2},
        {"then None", false, false, {1, std::nullopt}, -1},
        {"a lane no tool maps to", false, true, {0}, -1},
        {"plugin present", true, false, {2}, -1},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendAd5xIfs> reg(nullptr, nullptr);
        AmsBackendAd5xIfs& backend = *reg;
        for (int i = 0; i < 4; ++i) {
            REQUIRE(backend.set_tool_mapping(i, i).success());
        }
        if (row.unmap_t0) {
            REQUIRE(backend.set_tool_mapping(0, /*slot=*/-1).success());
        }
        Ad5xIfsTestAccess::set_has_ifs_vars(backend, row.plugin);
        for (const auto& slot : row.frames) {
            AmsBackendAd5xIfs::ZColorSilentResult r;
            r.saw_valid_response = true;
            r.ifs_active = true;
            r.extruder_slot = slot;
            if (slot) {
                r.slots[static_cast<size_t>(*slot)] =
                    AmsBackendAd5xIfs::ZColorSlot{"PLA", "FFFFFF"};
            }
            Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
        }
        CHECK(Ad5xIfsTestAccess::active_tool(backend) == row.active);
    }
}

TEST_CASE_METHOD(RegisteredAd5xIfs, "AD5X IFS coerces a material name to the firmware's whitelist",
                 "[ams][ad5x_ifs]") {
    const auto supported = backend.get_supported_materials();
    REQUIRE(supported.has_value());
    REQUIRE(supported->size() == 7);
    struct Row {
        const char* input;
        const char* material;
    };
    const Row rows[] = {
        {"PLA", "PLA"},
        {"PLA-CF", "PLA-CF"},
        {"SILK", "SILK"},
        {"TPU", "TPU"},
        {"ABS", "ABS"},
        {"PETG", "PETG"},
        {"PETG-CF", "PETG-CF"},
        {"Pla", "PLA"},
        {"petg-cf", "PETG-CF"},
        {"silk", "SILK"}, // case
        {"PLA+", "PLA"},
        {"ASA", "ABS"}, // compat group
        {"PEEK", "PLA"},
        {"", "PLA"},
        {"Nonsense", "PLA"}, // the first entry
        // The filament database groups silk under PLA; the AD5X keeps it apart.
        {"Silk PLA", "SILK"},
        {"PLA Silk", "SILK"},
        {"silk pla", "SILK"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.input);
        CHECK(backend.normalize_material(row.input) == row.material);
    }
}

TEST_CASE_METHOD(WiredAd5xIfs, "AD5X IFS IFS_STATUS Chan seats a lane and ends an unload",
                 "[ams][ad5x_ifs][phase]") {
    int changes = 0;
    backend.set_event_callback([&](const std::string& event, const std::string&) {
        changes += event == helix::AmsBackend::EVENT_STATE_CHANGED;
    });
    backend.fire_status(helix::test::make_head_sensor(true));
    AmsBackendAd5xIfs::ZColorSilentResult r;
    r.saw_valid_response = true;
    r.ifs_chan = 1;
    changes = 0;
    Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
    CHECK(backend.get_current_slot() == 0);
    CHECK(changes > 0);

    REQUIRE(backend.set_tool_mapping(3, 3).success());
    r.ifs_chan = 4;
    Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
    CHECK(Ad5xIfsTestAccess::active_tool(backend) == 3);

    Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/true);
    backend.fire_status(helix::test::make_extruder(230.0, 230.0));
    backend.fire_status(helix::test::make_head_sensor(false));
    r.ifs_chan = 0;
    Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
    CHECK(backend.get_current_action() == AmsAction::IDLE);
    CHECK_FALSE(Ad5xIfsTestAccess::phase_active(backend));
}
