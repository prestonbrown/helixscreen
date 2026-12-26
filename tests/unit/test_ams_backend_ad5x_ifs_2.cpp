// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ad5x_ifs_test_fixtures.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/update_queue_test_access.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_state.h"
#include "ams_types.h"
#include "filament_op_router.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_translation.h"
#include "moonraker_api_mock.h"
#include "printer_state.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"

#include <chrono>
#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::Ad5xIfsTestAccess;
using helix::AmsAction;
using helix::AmsBackendAd5xIfs;
using helix::SlotInfo;
using helix::SlotStatus;

using helix::test::json;
using helix::test::make_extruder;
using helix::test::make_head_sensor;
using helix::test::make_save_variables;
using helix::test::make_zcolor;
using helix::test::RegisteredAd5xIfs;
using helix::test::standard_variables;
using helix::test::WiredAd5xIfs;
using json = nlohmann::json;

TEST_CASE_METHOD(WiredAd5xIfs, "AD5X IFS phase: RESPOND line sets target before any extruder frame",
                 "[ams][ad5x_ifs][phase]") {
    Ad5xIfsTestAccess::set_head_filament(backend, true);
    Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/true);

    // Firmware emits the heat target via RESPOND before the first temp tick.
    Ad5xIfsTestAccess::on_gcode_response_line(backend, "// Heating the nozzle to 240 degrees");

    // Detail should reflect the parsed 240°C target even with no extruder frame.
    REQUIRE(Ad5xIfsTestAccess::operation_detail(backend) == "Heating nozzle to 240°C");

    // A temp frame whose target is 240 reaches target → CUTTING.
    backend.fire_status(make_extruder(240.0, 240.0));
    REQUIRE(backend.get_current_action() == AmsAction::CUTTING);
}

TEST_CASE_METHOD(WiredAd5xIfs,
                 "AD5X IFS phase: a load's own heat target reopens HEATING over a leftover one",
                 "[ams][ad5x_ifs][phase]") {
    // Bundle 27557RA5: a nozzle left holding 121°C by Clean Nozzle. The op seeds that
    // target, sits on it, then the macro announces 220°C and heats for a minute.
    Ad5xIfsTestAccess::set_head_filament(backend, false);
    backend.fire_status(make_extruder(121.0, 121.0));
    Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/false);
    backend.fire_status(make_extruder(121.0, 121.0));

    SECTION("announced by the macro's RESPOND line") {
        Ad5xIfsTestAccess::on_gcode_response_line(backend, "// Heating the nozzle to 220 degrees");
        REQUIRE(backend.get_current_action() == AmsAction::HEATING);
    }
    SECTION("seen first in an extruder frame") {
        backend.fire_status(make_extruder(150.0, 220.0));
        REQUIRE(backend.get_current_action() == AmsAction::HEATING);
    }

    backend.fire_status(make_extruder(220.0, 220.0));
    REQUIRE(backend.get_current_action() == AmsAction::LOADING);
}

TEST_CASE("AD5X IFS phase: RESPOND direction disambiguation", "[ams][ad5x_ifs][phase]") {
    SECTION("\"Unloading filament\" marks an unload op") {
        helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
        Ad5xIfsTestAccess::set_head_filament(backend, true);
        // Begin as a load, then a RESPOND line corrects the direction to unload.
        Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/false);
        Ad5xIfsTestAccess::on_gcode_response_line(backend, "// Unloading filament from IFS");
        // Reaching target on an unload op → CUTTING (not LOADING).
        backend.fire_status(make_extruder(230.0, 230.0));
        REQUIRE(backend.get_current_action() == AmsAction::CUTTING);
    }

    SECTION("\"Loading filament\" marks a load op") {
        helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
        Ad5xIfsTestAccess::set_head_filament(backend, false);
        // Begin as an unload, then a RESPOND line corrects the direction to load.
        Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/true);
        Ad5xIfsTestAccess::on_gcode_response_line(backend, "// Loading filament into IFS");
        // Reaching target on a load op → LOADING (not CUTTING).
        backend.fire_status(make_extruder(230.0, 230.0));
        REQUIRE(backend.get_current_action() == AmsAction::LOADING);
    }
}

TEST_CASE_METHOD(WiredAd5xIfs, "AD5X IFS phase: head drop during LOAD is progress",
                 "[ams][ad5x_ifs][phase][1065]") {
    // A swap: another lane is seated, so the load starts with the head made and
    // the macro's implicit unload drops it.
    Ad5xIfsTestAccess::set_head_filament(backend, true);
    Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/false);
    backend.fire_status(make_extruder(230.0, 230.0));
    REQUIRE(backend.get_current_action() == AmsAction::LOADING);

    Ad5xIfsTestAccess::set_progress_age(backend, std::chrono::seconds(15));
    REQUIRE(backend.get_system_info().operation_indeterminate);

    backend.fire_status(make_head_sensor(false));
    CHECK(backend.get_current_action() == AmsAction::LOADING);
    CHECK_FALSE(backend.get_system_info().operation_indeterminate);
}

// A removed lessWaste/bambufy plugin leaves its save_variables rows behind, so
// they count only while the _IFS_VARS macro is known to exist. Klipper rejecting
// the command latches it missing again.
TEST_CASE_METHOD(WiredAd5xIfs, "AD5X IFS reads plugin rows only while the _IFS_VARS macro exists",
                 "[ams][ad5x_ifs]") {
    json stale = standard_variables();
    stale["less_waste_current_tool"] = 2;
    stale["less_waste_external"] = 1;
    const json bambufy = {
        {"bambufy_tools", json::array({1, 2, 3, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5})}};

    // Until the macro is confirmed, nothing in the rows applies.
    CHECK_FALSE(Ad5xIfsTestAccess::has_ifs_vars(backend));
    backend.fire_status(make_save_variables(stale));
    CHECK_FALSE(Ad5xIfsTestAccess::has_ifs_vars(backend));
    CHECK(Ad5xIfsTestAccess::active_tool(backend) == -1);
    CHECK_FALSE(Ad5xIfsTestAccess::external_mode(backend));
    CHECK_FALSE(backend.is_bypass_active());

    Ad5xIfsTestAccess::set_ifs_macro_confirmed_missing(backend, false);
    backend.fire_status(make_save_variables(json{{"some_other_var", 42}}));
    CHECK_FALSE(Ad5xIfsTestAccess::has_ifs_vars(backend));
    backend.fire_status(make_save_variables(bambufy));
    CHECK(Ad5xIfsTestAccess::has_ifs_vars(backend));
    Ad5xIfsTestAccess::set_var_prefix(backend, "less_waste");
    backend.fire_status(make_save_variables(stale));
    CHECK(Ad5xIfsTestAccess::has_ifs_vars(backend));
    CHECK(Ad5xIfsTestAccess::active_tool(backend) == 2);
    CHECK(Ad5xIfsTestAccess::external_mode(backend));
    CHECK(backend.is_bypass_active());

    Ad5xIfsTestAccess::on_gcode_response_line(backend, "// Unknown command:\"_IFS_VARS\"");
    CHECK_FALSE(Ad5xIfsTestAccess::has_ifs_vars(backend));
    for (const json& rows : {standard_variables(), bambufy}) {
        backend.fire_status(make_save_variables(rows));
        CHECK_FALSE(Ad5xIfsTestAccess::has_ifs_vars(backend));
    }
}

// On native ZMOD the silk sensors (GET_ZCOLOR, IFS_STATUS Ports) own presence.
// Identity survives an eject (#1071), so neither the file nor a slot write may
// infer presence from it. Only a zmod without SILENT has nothing else to ask.
TEST_CASE_METHOD(RegisteredAd5xIfs, "AD5X IFS native ZMOD presence comes from the silk sensors",
                 "[ams][ad5x_ifs]") {
    REQUIRE_FALSE(Ad5xIfsTestAccess::has_per_port_sensors(backend));
    const char* file = R"({"FFMInfo":{"ffmColor1":"#161616","ffmType1":"PLA",
                                      "ffmColor2":"#FF0000","ffmType2":"PETG"}})";
    const auto present = [this](int i) { return Ad5xIfsTestAccess::port_presence(backend, i); };

    SECTION("SILENT supported") {
        REQUIRE(Ad5xIfsTestAccess::zcolor_silent_supported(backend));
        Ad5xIfsTestAccess::parse_adventurer_json(backend, file);
        CHECK_FALSE(present(0));
        CHECK_FALSE(present(1));
        CHECK(backend.get_slot_info(0).status == SlotStatus::EMPTY);

        AmsBackendAd5xIfs::ZColorSilentResult r;
        r.saw_valid_response = true;
        r.ifs_active = true;
        r.slots[0] = AmsBackendAd5xIfs::ZColorSlot{"PLA", "161616"};
        r.slots[1] = AmsBackendAd5xIfs::ZColorSlot{"PETG", "FF0000"};
        Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
        CHECK(present(0));
        CHECK(backend.get_slot_info(1).is_present());

        // Lane 1 is pulled; a poll that changed lane 2 still names lane 1's color.
        r.slots[0] = {};
        Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
        Ad5xIfsTestAccess::parse_adventurer_json(
            backend, R"({"FFMInfo":{"ffmColor1":"#161616","ffmType1":"PLA",
                                    "ffmColor2":"#00AAFF","ffmType2":"PETG"}})");
        CHECK_FALSE(present(0));
        CHECK(backend.get_slot_info(0).status == SlotStatus::EMPTY);

        // Once Ports has spoken, a write of any lane leaves presence alone, be it
        // the weight poll's read-modify-write or a user's edit.
        AmsBackendAd5xIfs::ZColorSilentResult ports;
        ports.saw_valid_response = true;
        ports.ifs_chan = 0;
        ports.ifs_ports = std::vector<bool>{false, false, false, false};
        Ad5xIfsTestAccess::apply_zcolor_result(backend, ports);
        REQUIRE(Ad5xIfsTestAccess::ifs_status_ports_seen(backend));
        for (int i = 0; i < 4; ++i) {
            SlotInfo slot = backend.get_slot_info(i);
            slot.material = "PETG";
            slot.color_rgb = 0xED2C2C;
            slot.spoolman_id = 7;
            slot.remaining_weight_g = 218.0f;
            slot.total_weight_g = 1000.0f;
            helix::test::apply_edit(backend, i, slot);
        }
        for (int i = 0; i < 4; ++i) {
            CHECK_FALSE(present(i));
            CHECK(backend.get_slot_info(i).status == SlotStatus::EMPTY);
        }
    }

    SECTION("pre-SILENT zmod infers presence from the file") {
        Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
        Ad5xIfsTestAccess::parse_adventurer_json(backend, file);
        CHECK(present(0));
        CHECK(present(1));
        CHECK(backend.get_slot_info(0).is_present());
    }

    // A dialog reply degrades the same frame to a prompt and can latch SILENT
    // off; its Ports still own presence (#981).
    SECTION("Ports from a prompt reply outrank the file") {
        Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
        AmsBackendAd5xIfs::ZColorSilentResult r;
        r.saw_valid_response = true;
        r.ifs_active = true;
        r.is_prompt_fallback = true;
        r.ifs_chan = 2;
        r.ifs_ports = std::vector<bool>{false, true, true, true};
        Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
        Ad5xIfsTestAccess::parse_adventurer_json(backend, file);
        CHECK(backend.get_slot_info(0).status == SlotStatus::EMPTY);
        for (int i = 1; i < 4; ++i) {
            CHECK(backend.get_slot_info(i).is_present());
        }
    }
}

namespace {

/// One GET_ZCOLOR frame: Chan @p chan with @p ports, slots 1 and 2 filled in.
void apply_seat_frame(AmsBackendAd5xIfs& backend, int chan, std::vector<bool> ports) {
    AmsBackendAd5xIfs::ZColorSilentResult r;
    r.saw_valid_response = true;
    r.ifs_active = true;
    r.ifs_chan = chan;
    r.ifs_ports = std::move(ports);
    r.slots[0] = AmsBackendAd5xIfs::ZColorSlot{"PLA", "111111"};
    r.slots[1] = AmsBackendAd5xIfs::ZColorSlot{"PETG", "222222"};
    Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
}

} // namespace

// After a power cycle no lane is seated yet, but the remembered lane is. Its tail
// frame (port empty, head switch reading filament, Chan and FFMInfo.channel agreeing)
// seats it and keeps it loaded.
TEST_CASE_METHOD(RegisteredAd5xIfs,
                 "AD5X IFS a remembered lane with filament at the head is seated on its tail frame",
                 "[ams][ad5x_ifs][insert_presence]") {
    Ad5xIfsTestAccess::set_head_filament(backend, true);
    Ad5xIfsTestAccess::set_head_switch(backend, true, true);
    Ad5xIfsTestAccess::set_ffm_channel(backend, 2);
    Ad5xIfsTestAccess::set_persisted_seated_slot(backend, 1);
    REQUIRE(Ad5xIfsTestAccess::seated_chan(backend) == 0);

    apply_seat_frame(backend, 2, {true, false, true, true});

    CHECK(Ad5xIfsTestAccess::seated_chan(backend) == 2);
    CHECK(backend.get_slot_info(1).status == SlotStatus::LOADED);
}

// Material or color can arrive a frame before Ports marks the lane present, so a
// detector holds its baseline on an absent lane; an eject still baselines the
// material to "" (#1065).
TEST_CASE_METHOD(RegisteredAd5xIfs, "AD5X IFS insert detectors hold through presence lag",
                 "[ams][ad5x][ifs][1065]") {
    const auto type = [this](const char* material, bool present) {
        return Ad5xIfsTestAccess::check_external_type_change(backend, 0, material, present);
    };
    const auto color = [this](uint32_t rgb, bool present) {
        return Ad5xIfsTestAccess::check_external_color_change(backend, 0, rgb, present);
    };
    CHECK_FALSE(type("PETG", true));
    CHECK_FALSE(color(0xFF0000, true));

    CHECK_FALSE(type("PLA", false));
    CHECK_FALSE(color(0x00FF00, false));
    CHECK(Ad5xIfsTestAccess::last_firmware_material(backend, 0) == "PETG");
    CHECK(Ad5xIfsTestAccess::last_firmware_color(backend, 0) == 0xFF0000u);
    CHECK(type("PLA", true));
    CHECK(color(0x00FF00, true));

    // Eject: no material, the gray placeholder color still read.
    CHECK_FALSE(Ad5xIfsTestAccess::check_external_type_change(backend, 0, "", false, 0x808080u));
    CHECK(Ad5xIfsTestAccess::last_firmware_material(backend, 0) == "");
    CHECK(type("PLA", true));
}
