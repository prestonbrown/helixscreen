// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_insert_notice.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ad5x_ifs_test_fixtures.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/update_queue_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/http_executor.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "filament_variants.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "moonraker_api_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::Ad5xIfsTestAccess;
using helix::AmsAction;
using helix::AmsBackendAd5xIfs;
using helix::AmsResult;
using helix::kAmsDefaultSlotColor;
using helix::SlotInfo;

using helix::test::Ad5xIfsTmpCacheDir;
using helix::test::Ad5xRunoutFixture;
using helix::test::IfsLaneTruth;
using helix::test::json;
using helix::test::macro_changes_state;
using helix::test::make_port_sensor;
using helix::test::make_save_variables;
using helix::test::RegisteredAd5xIfs;
using helix::test::seed_standard_colors;
using helix::test::zmod_change_frame;
using json = nlohmann::json;

// The detail is assembled from translatable pieces, each a whole sentence with
// the variable part as `{}`, so translators can reorder it. ZMOD's own Infinite
// Spool Mode runs on every head runout, so stock never claims no switchover.
TEST_CASE_METHOD(RegisteredAd5xIfs, "AD5X IFS runout detail reads as whole sentences",
                 "[ams][ad5x_ifs][runout][i18n][1250]") {
    struct Row {
        const char* name;
        const char* prefix; // nullptr = no plugin
        std::optional<bool> backup;
        bool backup_lane;
        std::vector<const char*> says;
    };
    const Row rows[] = {
        {"stock ZMOD",
         nullptr,
         std::nullopt,
         false,
         {"Infinite Spool Mode will switch to a slot", "No slot currently matches.", "type",
          "color", "port sensor"}},
        {"a matching backup lane", nullptr, std::nullopt, true, {"Slot 3 matches."}},
        {"plugin setting unreadable",
         "bambufy",
         std::nullopt,
         false,
         {"bambufy is installed, but its Endless Spool setting could not be read"}},
        {"plugin backup off",
         "less_waste",
         false,
         false,
         {"lessWaste is installed but its Endless Spool setting is turned off"}},
        {"plugin backup on", "bambufy", true, false, {"bambufy", "type", "color", "port sensor"}},
    };
    Ad5xIfsTestAccess::set_port_presence(backend, 0, true);
    Ad5xIfsTestAccess::set_material(backend, 0, "PLA");
    Ad5xIfsTestAccess::set_color(backend, 0, "FF0000");
    Ad5xIfsTestAccess::set_material(backend, 2, "PLA");
    Ad5xIfsTestAccess::set_color(backend, 2, "FF0000");
    for (const auto& row : rows) {
        INFO(row.name);
        Ad5xIfsTestAccess::set_port_presence(backend, 2, row.backup_lane);
        if (row.prefix) {
            Ad5xIfsTestAccess::set_var_prefix(backend, row.prefix);
        }
        Ad5xIfsTestAccess::set_runout_state(backend, 0, row.prefix != nullptr, row.backup);
        const std::string detail = Ad5xIfsTestAccess::runout_detail(backend);
        for (const char* text : row.says) {
            CAPTURE(text, detail);
            CHECK(detail.find(text) != std::string::npos);
        }
        CHECK(detail.find("will not change to a backup spool") == std::string::npos);
        CHECK(detail.find("No auto-switchover plugin") == std::string::npos);
    }
}

// Endless spool: the shared abstraction over the plugin state

// ZMOD's own "Infinite Spool Mode" (ANALOG_PRUTOK) runs on every head runout
// with no toggle. A plugin has one, variable_backup, which HelixScreen only
// reads: writing it rides a latch that can silently stop working. Unread is
// Unknown, never Off.
TEST_CASE("AD5X IFS plugin detection names the provider and its backup state",
          "[ams][ad5x_ifs][endless_spool][runout][1250]") {
    using namespace helix::printer;
    using B = AmsBackendAd5xIfs;
    struct Row {
        const char* name;
        const char* saved;  // the plugin's save_variables row, nullptr = none
        bool macro_present; // _IFS_VARS seen; rows of an uninstalled plugin linger
        B::IfsPlugin plugin;
        int backup;
        const char* provider;
        EndlessSpoolRestriction restriction;
    };
    const Row rows[] = {
        {"stock", nullptr, false, B::IfsPlugin::None, B::kBackupOn, "zmod",
         EndlessSpoolRestriction::FirmwareManaged},
        {"lessWaste", "less_waste_tools", true, B::IfsPlugin::LessWaste, B::kBackupUnknown,
         "lessWaste", EndlessSpoolRestriction::PluginReadOnly},
        {"bambufy", "bambufy_tools", true, B::IfsPlugin::Bambufy, B::kBackupUnknown, "bambufy",
         EndlessSpoolRestriction::PluginReadOnly},
        {"stale rows, no macro", "less_waste_tools", false, B::IfsPlugin::None, B::kBackupOn,
         "zmod", EndlessSpoolRestriction::FirmwareManaged},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::StartedBackend<B> backend;
        if (row.macro_present) {
            Ad5xIfsTestAccess::set_ifs_macro_confirmed_missing(backend, false);
        }
        if (row.saved) {
            backend.fire_status(make_save_variables(json{{row.saved, json::array({1, 2, 3, 4})}}));
        }
        CHECK(backend.get_plugin() == row.plugin);
        CHECK_FALSE(backend.plugin_backup_enabled().has_value());
        CHECK(Ad5xIfsTestAccess::backup_state(backend) == row.backup);

        const auto caps = backend.get_endless_spool_capabilities();
        CHECK(caps.availability == EndlessSpoolAvailability::Available);
        CHECK(caps.enabled == (row.backup == B::kBackupOn ? EndlessSpoolEnabled::On
                                                          : EndlessSpoolEnabled::Unknown));
        CHECK(caps.editability == EndlessSpoolEditability::ReadOnly);
        CHECK(caps.restriction == row.restriction);
        CHECK(caps.provider == row.provider);
        CHECK(caps.available());
        CHECK_FALSE(caps.editable());
    }
}

TEST_CASE("AD5X IFS reads variable_backup from the plugin's macro and never writes it",
          "[ams][ad5x_ifs][endless_spool][runout][1250]") {
    using namespace helix::printer;
    helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
    Ad5xIfsTestAccess::set_has_ifs_vars(backend, true);

    // A dict without the variable, or Klipper's empty "no such object", is no answer.
    CHECK_FALSE(macro_changes_state(backend, json{{"variable_tools", json::array({1, 2, 3, 4})}}));
    CHECK_FALSE(macro_changes_state(backend, json::object()));
    CHECK_FALSE(backend.plugin_backup_enabled().has_value());

    struct Step {
        json value; // int or bool
        bool changes;
        bool on;
    };
    const Step steps[] = {{0, true, false},
                          {1, true, true},
                          {false, true, false},
                          {0, false, false},
                          {1, true, true}};
    for (const auto& step : steps) {
        CAPTURE(step.value.dump());
        CHECK(macro_changes_state(backend, json{{"variable_backup", step.value}}) == step.changes);
        CHECK(backend.plugin_backup_enabled() == std::optional<bool>{step.on});
        CHECK(backend.get_endless_spool_capabilities().enabled ==
              (step.on ? EndlessSpoolEnabled::On : EndlessSpoolEnabled::Off));
    }

    const auto result = backend.set_endless_spool_backup(0, 1);
    CHECK(result.result == AmsResult::NOT_SUPPORTED);
    CHECK(result.user_msg ==
          endless_spool_restriction_text(EndlessSpoolRestriction::PluginReadOnly));
    CHECK_FALSE(backend.reset_endless_spool().success());
    // The firmware picks the backup lane at runout time: no per-slot relation.
    seed_standard_colors(backend);
    CHECK(backend.get_endless_spool_config().empty());
}

TEST_CASE_METHOD(RegisteredAd5xIfs,
                 "AD5X IFS overrides the eligibility rule with type+colour+presence",
                 "[ams][ad5x_ifs][endless_spool][eligibility][1250]") {
    // Lane 0: PLA / FF0000, present.
    Ad5xIfsTestAccess::set_port_presence(backend, 0, true);
    Ad5xIfsTestAccess::set_material(backend, 0, "PLA");
    Ad5xIfsTestAccess::set_color(backend, 0, "FF0000");

    SECTION("the generic material-compatibility default would say yes; AD5X says no") {
        // Same material, different colour. filament::are_materials_compatible()
        // (the AmsBackend default) accepts this; AD5X must not, because the
        // firmware's own switchover is colour-matched too.
        Ad5xIfsTestAccess::set_port_presence(backend, 2, true);
        Ad5xIfsTestAccess::set_material(backend, 2, "PLA");
        Ad5xIfsTestAccess::set_color(backend, 2, "00FF00");

        REQUIRE(filament::materials_compatible("PLA", "PLA"));
        REQUIRE(backend.endless_spool_backup_eligibility(0, 2) ==
                helix::printer::BackupEligibility::Incompatible);
    }

    SECTION("an absent port is not eligible even on an exact match") {
        Ad5xIfsTestAccess::set_material(backend, 2, "PLA");
        Ad5xIfsTestAccess::set_color(backend, 2, "FF0000");
        Ad5xIfsTestAccess::set_port_presence(backend, 2, false);
        REQUIRE(backend.endless_spool_backup_eligibility(0, 2) ==
                helix::printer::BackupEligibility::Incompatible);
    }

    SECTION("exact type + colour + presence is eligible, case-insensitively") {
        Ad5xIfsTestAccess::set_port_presence(backend, 2, true);
        Ad5xIfsTestAccess::set_material(backend, 2, "pla");
        Ad5xIfsTestAccess::set_color(backend, 2, "ff0000");
        REQUIRE(backend.endless_spool_backup_eligibility(0, 2) ==
                helix::printer::BackupEligibility::Eligible);
        // And it is the same rule the firmware-match scan uses.
        REQUIRE(Ad5xIfsTestAccess::find_backup_slot(backend, 0) == 2);
    }

    SECTION("self and out-of-range are never eligible") {
        using helix::printer::BackupEligibility;
        REQUIRE(backend.endless_spool_backup_eligibility(0, 0) == BackupEligibility::Incompatible);
        REQUIRE(backend.endless_spool_backup_eligibility(0, AmsBackendAd5xIfs::kDefaultPorts) ==
                BackupEligibility::Incompatible);
        REQUIRE(backend.endless_spool_backup_eligibility(-1, 0) == BackupEligibility::Incompatible);
    }

    SECTION("a filled grade is refused outright, never softened") {
        // The base rule would answer GradeDiffers here and let the user proceed.
        // AD5X must not: its firmware matches the type string exactly, so a
        // PLA-CF lane will simply never be selected for a PLA runout, and
        // offering it as a choosable option would promise a swap that cannot
        // happen. A backend's verdict is about what its firmware will do.
        Ad5xIfsTestAccess::set_port_presence(backend, 2, true);
        Ad5xIfsTestAccess::set_material(backend, 2, "PLA-CF");
        Ad5xIfsTestAccess::set_color(backend, 2, "FF0000");
        REQUIRE(backend.endless_spool_backup_eligibility(0, 2) ==
                helix::printer::BackupEligibility::Incompatible);
    }
}

// Firmware default routing
//
// The AD5X is the one backend whose default map is neither identity nor a
// bounded-head table: lessWaste publishes an arbitrary 16-entry tool -> port
// map that the user can rearrange. Ports are 1-BASED and 5 is the unmapped
// sentinel, so the conversion to 0-based heads is the obvious place to get an
// off-by-one, which is why it is pinned with a deliberately non-identity map.

TEST_CASE_METHOD(RegisteredAd5xIfs, "AD5X without IFS vars falls back to lane-per-tool",
                 "[ams][ad5x][routing]") {
    // Native zMod never populates tool_map_ (has_ifs_vars_ stays false). Answering
    // an all-unmapped table there would strand every tool as AUTO, so the backend
    // must fall back rather than publish a table it does not have.

    auto routing = backend.firmware_default_routing();

    CHECK(routing.head(0) == 0);
    CHECK(routing.head(3) == 3);
}

TEST_CASE("clearing an AD5X port takes the linked spool's brand off it",
          "[ams][ad5x_ifs][lane][1672]") {
    // The clear the context menu performs: ui_ams_detail blanks the identity
    // fields, drops the Spoolman handles, and commits that as a user edit.
    //
    // apply_user_edit() paints the lane onto the port while it runs, and at
    // that moment the lane still carries the record for the spool being
    // unlinked - commit_user_edit() drops it only once apply_user_edit() has
    // returned. Without settle_port_locked() holding the caller's identity
    // across that paint, the outgoing spool's brand lands back on a port the
    // user just cleared, and no later paint can retire it: nothing states a
    // brand any more, and apply_resolved() leaves an unobserved field standing.
    Ad5xIfsTmpCacheDir tmp("clear_takes_the_brand");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(&api, nullptr);
    AmsBackendAd5xIfs& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ifs");
    Ad5xIfsTestAccess::inject_override_store(backend, std::move(store));

    SpoolInfo spool;
    spool.id = 1;
    spool.vendor = "Polymaker";
    spool.filament_name = "PolyLite PETG";
    spool.material = "PETG";
    spool.color_hex = "FF00FF";
    helix::test::spool_states(backend, 0, spool);
    backend.repaint_slot_from_lane(0);

    const SlotInfo linked = backend.get_slot_info(0);
    REQUIRE(linked.brand == "Polymaker");
    REQUIRE(linked.spoolman_id == 1);

    // Field for field what ui_ams_detail.cpp#handle_menu_action does on
    // CLEAR_SPOOL. The default colour and the multi-colour list matter to the
    // shape of the record this leaves behind: declares_color() is what
    // classify_declaration() keys on, so a clear that left a declarable colour
    // standing would file the user's word where a real one files a memory.
    helix::test::edit_slot_as_user(backend, 0, helix::test::funnel_cleared_copy(linked));

    // The brand is the assertion this test exists for: nothing states one any
    // more, and apply_resolved() cannot retire a field no source observes, so
    // whatever stands here after the commit is what the port will show until
    // some source speaks. spoolman_id rides along as the binding half.
    const SlotInfo after = backend.get_slot_info(0);
    CHECK(after.brand.empty());
    CHECK(after.spoolman_id == 0);
}

// Own-write echo suppression (prestonbrown/helixscreen#1633) and the insert
// rule (prestonbrown/helixscreen#1710)

TEST_CASE("AD5X IFS echo guard refuses to arm without a presence boundary (#1633)",
          "[ams][ad5x_ifs][1633]") {
    // Native ZMOD reports no per-port presence and no IFS_STATUS Ports: no
    // signal on that machine can name the spool a write was made against, so
    // arming would withhold readings until the next edit. The guard must
    // refuse, which leaves the echo filing as VendorCache: the lesser harm,
    // and the design's explicit call for this hardware.
    Ad5xIfsTmpCacheDir tmp("ifs_echo_no_boundary");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(&api, nullptr);
    AmsBackendAd5xIfs& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ifs");
    Ad5xIfsTestAccess::inject_override_store(backend, std::move(store));
    // The write must succeed: a failed dispatch drops the staging through the
    // matched abandon and the echo would file for the wrong reason. The local
    // write path pins the write, so only the arm refusal can explain filing.
    Ad5xIfsTestAccess::set_local_adventurer_json_path(backend,
                                                      (tmp.path / "Adventurer5M.json").string());

    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#00FF00", "ffmType1": "PETG"}
    })");
    const auto lane = backend.lane_id(0);

    SlotInfo edit;
    edit.color_rgb = 0x7EC8E3;
    edit.material = "PLA";
    helix::test::edit_slot_as_user(backend, 0, edit);
    REQUIRE(std::filesystem::exists(tmp.path / "Adventurer5M.json"));
    helix::ui::UpdateQueue::instance().drain();

    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#7EC8E3", "ffmType1": "PLA"}
    })");
    auto vendor = helix::ams::lane_sources(lane).firmware;
    REQUIRE(vendor.has_value());
    CHECK(vendor->color_rgb == 0x7EC8E3u);
    CHECK(vendor->material == "PLA");
}

// The IFS reads nothing off a spool, so every sensor insert is No evidence and
// asks whether it is the same spool. Pre-SILENT zmod has only the file's color
// for presence, and our own edit writes it: a rise read there asks nothing, or
// Clear would wipe the user's fresh edit.
TEST_CASE("AD5X IFS offers Clear on a sensor insert, never on a file reading",
          "[ams][ad5x_ifs][1710]") {
    const bool from_file = GENERATE(false, true);
    CAPTURE(from_file);
    Ad5xIfsTmpCacheDir tmp("ifs_insert_notice");
    MockPrinter mock_printer;

    helix::test::RegisteredWired<AmsBackendAd5xIfs> backend_reg(&mock_printer.api);
    auto& backend = *backend_reg;
    Ad5xIfsTestAccess::inject_override_store(
        backend, std::make_unique<helix::ams::FilamentSlotOverrideStore>(&mock_printer.api, "ifs"));

    std::vector<ToastSeverity> toasts;
    helix::ui::reset_insert_offers_for_test();
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity severity, const std::string&, uint32_t) { toasts.push_back(severity); });
    auto asked = [&] {
        helix::ui::UpdateQueue::instance().drain();
        return toasts.size();
    };
    auto sensor = [&](bool present) {
        backend.fire_status(make_port_sensor(1, present));
        return asked();
    };
    auto poll = [&](const char* color, const char* type) {
        Ad5xIfsTestAccess::parse_adventurer_json(
            backend, json{{"FFMInfo", {{"ffmColor1", color}, {"ffmType1", type}}}}.dump());
        return asked();
    };

    if (from_file) {
        Ad5xIfsTestAccess::set_local_adventurer_json_path(
            backend, (tmp.path / "Adventurer5M.json").string());
        Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
        CHECK(poll("", "") == 0);
        SlotInfo edit;
        edit.color_rgb = 0x7EC8E3;
        edit.material = "PLA";
        helix::test::edit_slot_as_user(backend, 0, edit);
        CHECK(asked() == 0);
        // A stale poll reads the lane ejected, the next returns our write.
        CHECK(poll("", "") == 0);
        CHECK(poll("#7EC8E3", "PLA") == 0);
    } else {
        // A spool seated at boot is the baseline, not an insert.
        CHECK(sensor(true) == 0);
        CHECK(poll("#00FF00", "PETG") == 0);
    }

    CHECK(sensor(false) == 0);
    REQUIRE(sensor(true) == 1);
    CHECK(toasts[0] == ToastSeverity::INFO);
    // Presence restated with no removal is no new edge.
    CHECK(sensor(true) == 1);

    helix::ui::set_test_toast_hook(nullptr);
}

// A Z-Mod change that aborts mid-chain (INSERT_PRUTOK_IFS raising on a jam)
// never reaches END_CHANGE_FILAMENT, so last_data.channel never returns to 99.
TEST_CASE_METHOD(Ad5xRunoutFixture, "AD5X IFS gives up a Z-Mod change that never ends",
                 "[ams][ad5x_ifs][runout][1714]") {
    helix::test::RegisteredWired<AmsBackendAd5xIfs> backend_reg;
    auto& backend = *backend_reg;
    Ad5xIfsTestAccess::set_zcolor_supported(backend, false);

    // The head runs out, the sensor pauses the job, and ANALOG_PRUTOK starts
    // the change to a matching spool, which then jams.
    set_print_state(helix::PrintJobState::PRINTING);
    seat_then_drop_head(backend);
    REQUIRE(Ad5xIfsTestAccess::head_empty_armed(backend));
    set_print_state(helix::PrintJobState::PAUSED);
    backend.fire_status(zmod_change_frame(1));
    REQUIRE(backend.get_current_action() == AmsAction::SELECTING);
    Ad5xIfsTestAccess::age_head_empty(backend, std::chrono::seconds(600));
    REQUIRE_FALSE(Ad5xIfsTestAccess::evaluate_runout(backend));
    REQUIRE(backend.get_system_info().is_busy());

    // A slow swap is no error, and an abandoned one goes back to IDLE.
    Ad5xIfsTestAccess::age_reported(backend, std::chrono::seconds(170));
    CHECK(backend.get_system_info().action == AmsAction::SELECTING);
    Ad5xIfsTestAccess::age_reported(backend, std::chrono::seconds(181));
    CHECK(backend.get_system_info().action == AmsAction::IDLE);
    CHECK_FALSE(backend.get_system_info().is_busy());
    CHECK(backend.can_cancel_operation());

    // The runout prompt, the AD5X's only runout surface, can raise again.
    CHECK(Ad5xIfsTestAccess::evaluate_runout(backend));
    CHECK(backend.runout_active());

    // The user resumes; the fault clears.
    set_print_state(helix::PrintJobState::PRINTING);
    Ad5xIfsTestAccess::evaluate_runout(backend);
    REQUIRE(backend.get_current_action() == AmsAction::IDLE);

    // The stale channel is ignored until it reads idle; the next change counts.
    backend.fire_status(zmod_change_frame(1));
    CHECK(backend.get_current_action() == AmsAction::IDLE);
    backend.fire_status(zmod_change_frame(99));
    backend.fire_status(zmod_change_frame(2));
    CHECK(backend.get_current_action() == AmsAction::SELECTING);
}

TEST_CASE_METHOD(Ad5xRunoutFixture, "AD5X IFS gives up a Z-Mod change when the job ends",
                 "[ams][ad5x_ifs][1714]") {
    helix::test::RegisteredWired<AmsBackendAd5xIfs> backend_reg;
    auto& backend = *backend_reg;

    set_print_state(helix::PrintJobState::PRINTING);
    backend.fire_status(zmod_change_frame(1));
    REQUIRE(backend.get_current_action() == AmsAction::SELECTING);

    set_print_state(helix::PrintJobState::CANCELLED);
    CHECK(backend.get_system_info().action == AmsAction::IDLE);
}

// Purge over the bin: zMod's stock _G28 + _GOTO_TRASH ahead of a purge

TEST_CASE("AD5X IFS purge-bin gcode by macro set and job state",
          "[ams][ad5x_ifs][ad5x_bin_purge]") {
    struct Row {
        std::vector<std::string> macros;
        const char* idle;   // preamble with the machine free
        const char* held;   // preamble while a job holds it: never _G28
        const char* runout; // the runout recovery Purge
    };
    const char* bare_move = "M83\nG1 E50 F600";
    const Row rows[] = {
        {{"_G28", "_GOTO_TRASH", "PURGE_FILAMENT"},
         "_G28\n_GOTO_TRASH",
         "_GOTO_TRASH",
         "_GOTO_TRASH\nPURGE_FILAMENT"},
        {{"_G28", "_GOTO_TRASH"}, "_G28\n_GOTO_TRASH", "_GOTO_TRASH", bare_move},
        {{"_GOTO_TRASH", "PURGE_FILAMENT"}, "", "", bare_move},
        {{"_G28", "PURGE_FILAMENT"}, "", "", bare_move},
        {{"IFS_PURGE", "IFS_LOAD"}, "", "", bare_move}, // Forge-X
    };
    for (const auto& row : rows) {
        json objects = json::array({"save_variables"});
        for (const auto& m : row.macros) {
            objects.push_back("gcode_macro " + m);
        }
        helix::PrinterDiscovery hw;
        hw.parse_objects(objects);
        AmsBackendAd5xIfs backend(nullptr, nullptr);
        const helix::IPrintRouting& base = backend;
        CHECK(base.purge_preamble_gcode(false).empty()); // nothing until discovery
        backend.set_discovery(hw);
        INFO(objects.dump());
        CHECK(base.purge_preamble_gcode(false) == row.idle);
        CHECK(base.purge_preamble_gcode(true) == row.held);
        CHECK(AmsBackendAd5xIfs::runout_purge_gcode(AmsBackendAd5xIfs::bin_purge_macros(hw)) ==
              row.runout);
    }
}

TEST_CASE("AD5X IFS update_slot_weight preserves identity and does not write Adventurer5M.json",
          "[ams][ad5x_ifs][filament_slot_override][981]") {
    Ad5xIfsTmpCacheDir tmp("weight_only_preserves_identity");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(&api, nullptr);
    AmsBackendAd5xIfs& backend = *backend_reg;
    seed_standard_colors(backend); // firmware truth: slot 0 = PLA / #FF0000
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ifs");
    Ad5xIfsTestAccess::inject_override_store(backend, std::move(store));

    // A prior in-app edit: slot 0 holds PETG / #ABCDEF with a weight.
    helix::ams::FilamentSlotOverride locked;
    locked.material = "PETG";
    locked.color_rgb = 0xABCDEF;
    locked.color_set = true;
    locked.remaining_weight_g = 100.0f;
    Ad5xIfsTestAccess::seed_override(backend, 0, locked);

    // A sentinel Adventurer5M.json at the resolved local path. update_slot_weight
    // must leave it byte-for-byte untouched (apply_user_edit would rewrite it).
    const std::string json_path = (tmp.path / "Adventurer5M.json").string();
    const std::string sentinel = "{\"FFMInfo\":{\"ffmType1\":\"PETG\",\"sentinel\":true}}";
    { std::ofstream(json_path) << sentinel; }
    Ad5xIfsTestAccess::set_local_adventurer_json_path(backend, json_path);

    backend.update_slot_weight(0, /*remaining=*/42.0f, /*total=*/-1.0f, /*persist=*/true);

    // Weight updated; identity untouched.
    auto ovr = Ad5xIfsTestAccess::get_override(backend, 0);
    REQUIRE(ovr.has_value());
    CHECK(ovr->remaining_weight_g == 42.0f);
    CHECK(ovr->material == "PETG");
    CHECK(ovr->color_rgb == 0xABCDEFu);

    // Adventurer5M.json was NOT rewritten (#981).
    std::ifstream check(json_path);
    std::string after((std::istreambuf_iterator<char>(check)), std::istreambuf_iterator<char>());
    CHECK(after == sentinel);

    // get_slot_info weight reflects the in-memory update. (Material identity is
    // asserted on the override above; get_slot_info doesn't re-run
    // apply_overrides here, so it still shows firmware-level state — not what
    // this test is about.)
    CHECK(backend.get_slot_info(0).remaining_weight_g == 42.0f);
}

TEST_CASE("AD5X IFS debounce workers end with the backend", "[ams][ad5x][ad5x_ifs][threading]") {
    // Each debounce holds a fast-lane worker for its window. A backend torn
    // down mid-window has nothing left for that worker to do, so the worker
    // has to give the lane back at once rather than sleep the window out.
    using Clock = std::chrono::steady_clock;
    auto& fast = helix::http::HttpExecutor::fast();
    const auto settle_deadline = Clock::now() + std::chrono::seconds(3);
    while (fast.inflight() != 0 && Clock::now() < settle_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(fast.inflight() == 0);

    // Each bound sits well under its window, so a worker that sleeps the
    // window out fails it while a loaded shard still has room to clear one
    // that wakes on teardown.
    int bound_ms = 0;
    MockPrinter mock_printer;
    {
        helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(&mock_printer.api, nullptr);
        AmsBackendAd5xIfs& backend = *backend_reg;
        SECTION("Adventurer5M.json re-read") {
            bound_ms = 1000; // of a 2s window
            Ad5xIfsTestAccess::schedule_json_reread(backend);
        }
        SECTION("GET_ZCOLOR query") {
            bound_ms = 400; // of a 500ms window
            Ad5xIfsTestAccess::schedule_zcolor_query(backend);
        }
        SECTION("GET_ZCOLOR response collection") {
            bound_ms = 400; // of a 500ms window
            // The window starts in execute_gcode's success callback, which
            // may arrive on another thread after the call returns.
            Ad5xIfsTestAccess::query_zcolor_silent(backend);
            const auto submitted_deadline = Clock::now() + std::chrono::seconds(2);
            while (fast.inflight() == 0 && Clock::now() < submitted_deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        REQUIRE(fast.inflight() > 0);
    }

    const auto destroyed = Clock::now();
    const auto deadline = destroyed + std::chrono::seconds(3);
    while (fast.inflight() != 0 && Clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto waited =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - destroyed);
    CHECK(fast.inflight() == 0);
    CHECK(waited.count() < bound_ms);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE("AD5X IFS lane truth: an edit's colour and type go to the firmware, the rest to "
          "lane_data",
          "[ams][ad5x_ifs][lane_truth]") {
    IfsLaneTruth h("lane_truth_edit");

    SlotInfo edit = h.backend.get_slot_info(0);
    edit.brand = "Polymaker";
    edit.material = "PETG";
    edit.color_rgb = 0x00FF00;
    edit.remaining_weight_g = 500.0f;
    // Not PETG's own numbers, which stay unsaid.
    edit.nozzle_temp_min = 243;
    edit.bed_temp = 72;
    helix::test::edit_slot_as_user(h.backend, 0, edit);

    const nlohmann::json written = h.file();
    REQUIRE(written.is_object());
    CHECK(written["FFMInfo"]["ffmColor1"] == "#00FF00");
    CHECK(written["FFMInfo"]["ffmType1"] == "PETG");

    // The record never states a colour the firmware has not taken.
    nlohmann::json rec = h.record();
    REQUIRE(rec.is_object());
    CHECK(rec["vendor_name"] == "Polymaker");
    CHECK(rec["color"].is_null());
    CHECK(rec["material"].is_null());
    CHECK(rec["nozzle_temp"] == 243);
    CHECK(rec["bed_temp"] == 72);

    // Until the firmware echoes it, the lane shows the edit.
    CHECK(h.pending());
    CHECK(h.backend.get_slot_info(0).color_rgb == 0x00FF00u);
    CHECK(h.backend.get_slot_info(0).nozzle_print_temp() == 243);

    h.firmware("#00FF00", "PETG");
    IfsLaneTruth::drain();
    CHECK_FALSE(h.pending());
    rec = h.record();
    CHECK(rec["color"] == "#00FF00");
    CHECK(rec["material"] == "PETG");
    CHECK(rec["vendor_name"] == "Polymaker");
    const SlotInfo shown = h.backend.get_slot_info(0);
    CHECK(shown.color_rgb == 0x00FF00u);
    CHECK(shown.material == "PETG");
    CHECK(shown.brand == "Polymaker");
    CHECK(shown.nozzle_print_temp() == 243);
    CHECK(shown.bed_temp == 72);

    // Another type set on the printer's screen: PETG's temperatures go.
    h.firmware("#00FF00", "PLA");
    IfsLaneTruth::drain();
    CHECK(h.backend.get_slot_info(0).nozzle_print_temp() == 0);
    CHECK(h.record()["nozzle_temp"] != 243);
}

TEST_CASE("AD5X IFS lane truth: a refused firmware write leaves the record without the colour",
          "[ams][ad5x_ifs][lane_truth]") {
    IfsLaneTruth h("lane_truth_refused");
    Ad5xIfsTestAccess::set_local_adventurer_json_path(h.backend,
                                                      (h.tmp.path / "no/such/dir/A.json").string());

    SlotInfo edit = h.backend.get_slot_info(0);
    edit.material = "PETG";
    edit.color_rgb = 0x00FF00;
    edit.brand = "Polymaker";
    helix::test::edit_slot_as_user(h.backend, 0, edit);

    CHECK_FALSE(h.pending());
    const nlohmann::json rec = h.record();
    if (rec.is_object()) {
        CHECK(rec["color"].is_null());
        CHECK(rec["material"].is_null());
        CHECK(rec.value("vendor_name", nlohmann::json()).is_null());
    }
    const SlotInfo shown = h.backend.get_slot_info(0);
    CHECK(shown.color_rgb == 0xFF0000u);
    CHECK(shown.material == "PLA");
    CHECK(shown.brand.empty());
}

TEST_CASE("AD5X IFS lane truth: a CHANGE_ZCOLOR from the LCD beats the record",
          "[ams][ad5x_ifs][lane_truth]") {
    IfsLaneTruth h("lane_truth_lcd");
    helix::ams::FilamentSlotOverride stored;
    stored.brand = "Polymaker";
    stored.material = "PLA";
    stored.color_rgb = 0xFF0000;
    stored.color_set = true;
    Ad5xIfsTestAccess::seed_override(h.backend, 0, stored);

    Ad5xIfsTestAccess::on_gcode_response_line(h.backend,
                                              "CHANGE_ZCOLOR SLOT=1 HEX=0000FF TYPE=ABS");

    const SlotInfo shown = h.backend.get_slot_info(0);
    CHECK(shown.color_rgb == 0x0000FFu);
    CHECK(shown.material == "ABS");
    CHECK(shown.brand == "Polymaker");
    const nlohmann::json rec = h.record();
    REQUIRE(rec.is_object());
    CHECK(rec["color"] == "#0000FF");
    CHECK(rec["material"] == "ABS");
    CHECK(rec["vendor_name"] == "Polymaker");
}

TEST_CASE("AD5X IFS lane truth: a type the firmware spells its own way settles on its echo",
          "[ams][ad5x_ifs][lane_truth]") {
    IfsLaneTruth h("lane_truth_spelling");

    SlotInfo edit = h.backend.get_slot_info(0);
    edit.material = "Silk PLA";
    helix::test::edit_slot_as_user(h.backend, 0, edit);

    const auto pending = helix::ams::lane_sources(h.backend.lane_id(0)).pending;
    REQUIRE(pending.has_value());
    CHECK(pending->material == std::optional<std::string>("SILK"));

    h.firmware("#FF0000", "SILK");
    CHECK_FALSE(h.pending());
    CHECK(h.backend.get_slot_info(0).material == "SILK");
}

TEST_CASE("AD5X IFS lane truth: a firmware change before the first record read keeps the record",
          "[ams][ad5x_ifs][lane_truth]") {
    const nlohmann::json stored = {
        {"lane", "0"}, {"vendor_name", "Polymaker"}, {"material", "PLA"}, {"color", "#FF0000"}};
    IfsLaneTruth h("lane_truth_unread", stored, /*settle=*/false);

    Ad5xIfsTestAccess::set_has_ifs_vars(h.backend, true);

    // The read is still out: a firmware change must not save a bare record.
    h.firmware("#0000FF", "PLA");
    CHECK(h.record()["vendor_name"] == "Polymaker");

    // Once the read lands, the record takes the change it missed, and the
    // plugin's save_variables follow at the next file parse.
    IfsLaneTruth::drain();
    nlohmann::json rec = h.record();
    CHECK(rec["vendor_name"] == "Polymaker");
    CHECK(rec["color"] == "#0000FF");
    h.printer.client.clear_gcode_script_history();
    h.firmware("#0000FF", "PLA");
    bool pushed = false;
    for (const auto& g : h.printer.client.gcode_script_history()) {
        pushed = pushed || g.rfind("_IFS_VARS colors=", 0) == 0;
    }
    CHECK(pushed);

    h.firmware("#00FF00", "PLA");
    rec = h.record();
    CHECK(rec["vendor_name"] == "Polymaker");
    CHECK(rec["color"] == "#00FF00");
    IfsLaneTruth::drain();
}

TEST_CASE("AD5X IFS lane truth: an edit to a new color keeps its color list through the echo",
          "[ams][ad5x_ifs][filament_slot_override][multi_color]") {
    // Whether the lane's record already holds a color when the edit is made.
    const bool color_recorded = GENERATE(false, true);
    CAPTURE(color_recorded);
    IfsLaneTruth h("color_list_echo");
    if (color_recorded) {
        h.firmware("#F98D33", "PLA");
        IfsLaneTruth::drain();
        REQUIRE(h.record()["color"] == "#F98D33");
    }
    SlotInfo edit = h.backend.get_slot_info(0);
    edit.material = "SILK";
    edit.color_rgb = 0xF2C200;
    edit.multi_color_hexes = "#F2C200,#1E88E5";
    edit.color_mode = "coaxial";
    helix::test::edit_slot_as_user(h.backend, 0, edit);
    IfsLaneTruth::drain();
    REQUIRE(h.pending());

    h.firmware("#F2C200", "SILK");
    IfsLaneTruth::drain();
    CHECK_FALSE(h.pending());
    CHECK(h.record()["colors"] == nlohmann::json({"#F2C200", "#1E88E5"}));

    // A color set on the printer's screen is another filament, with no list.
    h.firmware("#0055FF", "SILK");
    IfsLaneTruth::drain();
    CHECK(h.record()["colors"].is_null());
}

TEST_CASE("AD5X IFS lane truth: a reading with no color leaves an edit waiting for its echo",
          "[ams][ad5x_ifs][filament_slot_override][translucent]") {
    IfsLaneTruth h("blank_before_echo");
    SlotInfo edit = h.backend.get_slot_info(0);
    edit.material = "PETG";
    edit.color_rgb = 0xE8E8FF;
    edit.translucent = true;
    helix::test::edit_slot_as_user(h.backend, 0, edit);

    h.firmware("", "?");
    h.firmware("#E8E8FF", "PETG");
    IfsLaneTruth::drain();
    CHECK_FALSE(h.pending());
    const auto record = Ad5xIfsTestAccess::get_override(h.backend, 0);
    REQUIRE(record.has_value());
    CHECK(record->translucent == std::optional<bool>(true));
}
