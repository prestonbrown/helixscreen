// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_cfs.h"
#include "ams_backend_cfs_split_common.h"

TEST_CASE("CFS Endless Spool switch follows the box-reported state", "[ams][cfs][endless_spool]") {
    // Boot reports every unit down; Up is the delta that connects one.
    enum class Step { Boot, Up, Full, RejectedOff, Restart, Fork, ForkDelta };
    struct Row {
        const char* name;
        int auto_refill; // -1 = the frames never carry it
        std::vector<Step> steps;
        EndlessSpoolEnabled enabled;
    };
    using On = EndlessSpoolEnabled;
    const Row row = GENERATE(
        Row{"no frame yet", 1, {}, On::Unknown}, Row{"a stock frame", 1, {Step::Full}, On::On},
        Row{"switched off", 0, {Step::Full}, On::Off},
        Row{"boot frame's on survives the unit coming up", 1, {Step::Boot, Step::Up}, On::On},
        Row{"boot frame's off survives it", 0, {Step::Boot, Step::Up}, On::Off},
        Row{"never carried", -1, {Step::Boot, Step::Up}, On::Unknown},
        Row{"a delta omitting it keeps it", 1, {Step::Full, Step::Up}, On::On},
        Row{"a restart forgets it", 1, {Step::Full, Step::Restart}, On::Unknown},
        Row{"a send Klipper rejects changes nothing", 1, {Step::Full, Step::RejectedOff}, On::On},
        Row{"a Fork slot delta keeps it", 1, {Step::Fork, Step::ForkDelta}, On::On});
    INFO(row.name);

    helix::test::StartedBackend<CfsAutoRefillHelper> backend;
    json full = make_runout_box(0);
    if (row.auto_refill < 0) {
        full.erase("auto_refill");
    } else {
        full["auto_refill"] = row.auto_refill;
    }
    for (Step step : row.steps) {
        if (step == Step::Boot) {
            backend.fire_status(make_cfs_notification(make_boot_box_all_units_down(full)));
        } else if (step == Step::Up) {
            backend.fire_status(make_cfs_notification(make_unit_up_delta(full)));
        } else if (step == Step::Full) {
            backend.fire_status(make_cfs_notification(full));
        } else if (step == Step::RejectedOff) {
            backend.reject = true;
            REQUIRE(backend.set_endless_spool_enabled(false).success());
            drain_calib_queue();
            REQUIRE(backend.captured.back() == "BOX_ENABLE_AUTO_REFILL ENABLE=0");
        } else if (step == Step::Restart) {
            CfsTestAccess::call_on_started(backend);
        } else if (step == Step::Fork) {
            backend.fire_status(make_cfs_notification(make_flat_fork_box()));
        } else {
            json delta = make_flat_fork_box();
            delta.erase("runout_swap_enabled");
            delta["slots"][2]["present"] = false;
            backend.fire_status(make_cfs_notification(delta));
        }
    }

    const auto caps = backend.get_endless_spool_capabilities();
    CHECK(caps.enabled == row.enabled);
    // A restart forgets whether the bit was reported, not the last value in the system info.
    if (row.steps.empty() || row.steps.back() != Step::Restart) {
        CHECK(backend.get_system_info().endless_spool_enabled == (row.enabled == On::On));
    }
    CHECK_FALSE(find_action(backend, "toggle_auto_refill").has_value());
    if (row.enabled == On::Unknown) {
        CHECK(caps.restriction == EndlessSpoolRestriction::NotReady);
    }
    if (row.steps.empty()) {
        CHECK(caps.editability == EndlessSpoolEditability::ReadOnly);
        CHECK_FALSE(caps.switchable);
        CHECK_FALSE(backend.set_endless_spool_enabled(true).success());
    } else if (row.steps.front() == Step::Full && row.enabled != On::Unknown) {
        CHECK(caps.switchable);
        CHECK(caps.restriction == EndlessSpoolRestriction::FirmwareManaged);
    }
}

TEST_CASE("CFS Endless Spool switch speaks the box module's dialect",
          "[ams][cfs][flat][endless_spool]") {
    helix::test::StartedBackend<CfsAutoRefillHelper> backend;
    auto enabled = [&] { return backend.get_endless_spool_capabilities().enabled; };
    auto set = [&](bool on) {
        backend.captured.clear();
        REQUIRE(backend.set_endless_spool_enabled(on).success());
        drain_calib_queue();
    };

    SECTION("stock: the sent state shows until the box reports its own") {
        const json full = make_runout_box(0);
        backend.fire_status(make_cfs_notification(full));
        set(true);
        CHECK(backend.captured == std::vector<std::string>{"BOX_ENABLE_AUTO_REFILL ENABLE=1"});
        set(false);
        CHECK(backend.captured == std::vector<std::string>{"BOX_ENABLE_AUTO_REFILL ENABLE=0"});
        CHECK(enabled() == EndlessSpoolEnabled::Off);
        backend.fire_status(make_cfs_notification(make_unit_up_delta(full)));
        CHECK(enabled() == EndlessSpoolEnabled::Off);
        backend.fire_status(make_cfs_notification(json{{"auto_refill", 1}}));
        CHECK(enabled() == EndlessSpoolEnabled::On);
    }

    SECTION("the identified fork sends its runout-swap setter") {
        backend.fire_status(make_cfs_notification(make_flat_fork_box()));
        set(false);
        CHECK(backend.captured == std::vector<std::string>{"_BOX_SET_RUNOUT_SWAP ENABLE=0"});
        CHECK(enabled() == EndlessSpoolEnabled::Off);
    }

    SECTION("an unidentified flat module is refused and sent nothing") {
        json box = make_flat_fork_box();
        box.erase("api_version");
        backend.fire_status(make_cfs_notification(box));
        backend.captured.clear();
        CHECK_FALSE(backend.get_endless_spool_capabilities().switchable);
        CHECK_FALSE(backend.set_endless_spool_enabled(true).success());
        CHECK(backend.captured.empty());
    }
}

// Bypass declaration lifetime — what actually means "the CFS took the feed back"
//
// Field evidence, K2 Plus 2026-08-18. Bypass was declared (BOX_ENABLE_CFS_PRINT
// ENABLE=0) at 23:13 and restored cleanly across a restart at 00:34 with the box
// still reporting enable=0. By the next restart `enable` had returned to 1 with
// no host command in between: no BOX_ENABLE_CFS_PRINT anywhere in klippy.log, no
// disable_bypass() in ours, and the prints in that window were plain Moonraker
// start_print calls from Fluidd, which runs nothing vendor-specific. The box
// re-arms itself.
//
// Dropping the declaration on `enable` alone therefore threw bypass away on the
// first full frame after every restart (partial frames omit the field, so it only
// ever bit at startup) while the external spool was still feeding the nozzle.

TEST_CASE("CFS with no unit on the bus feeds only the external spool", "[ams][cfs][bypass][1904]") {
    helix::test::StartedBackend<CfsRemapHelper> cfs;
    CfsTestAccess::answer_unit_registration(cfs, json::object());

    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    REQUIRE(cfs.get_system_info().units.empty());

    SECTION("an empty bus is external-spool-only, bypass with no declaration") {
        const auto info = cfs.get_system_info();
        CHECK(info.external_spool_only);
        CHECK_FALSE(CfsTestAccess::bypass_declared(cfs));
        CHECK(cfs.is_bypass_active());
        CHECK_FALSE(cfs.requires_slot_selection_for_load());
        // Nothing to switch between: the toggle has no other side.
        CHECK_FALSE(info.supports_bypass);
    }

    SECTION("the toolhead sensor decides whether the spool is loaded") {
        CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);
        cfs.fire_status(json{{"params", json::array({json::object(), 0})}});
        CHECK(cfs.get_system_info().current_slot == helix::ui::kExternalSpoolSlot);

        CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/false);
        cfs.fire_status(json{{"params", json::array({json::object(), 0})}});
        CHECK(cfs.get_system_info().current_slot == -1);
    }

    SECTION("unload of the loaded spool runs the external-spool script") {
        CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);
        cfs.fire_status(json{{"params", json::array({json::object(), 0})}});
        REQUIRE(cfs.unload_filament(helix::ui::kExternalSpoolSlot).result == AmsResult::SUCCESS);
        REQUIRE(cfs.dispatched.size() == 1);
        CHECK(cfs.dispatched[0] ==
              AmsBackendCfs::bypass_unload_gcode(CfsTestAccess::macro_variant(cfs),
                                                 /*has_quit_material=*/false));
    }

    SECTION("a unit coming online ends it, loaded spool included") {
        CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);
        cfs.fire_status(json{{"params", json::array({json::object(), 0})}});
        REQUIRE(cfs.get_system_info().current_slot == helix::ui::kExternalSpoolSlot);

        json box =
            make_single_unit_box({"101001", "-1", "-1", "-1"}, {"01A1A1A", "-1", "-1", "-1"});
        cfs.fire_status(make_cfs_notification(box));
        const auto info = cfs.get_system_info();
        CHECK_FALSE(info.external_spool_only);
        CHECK_FALSE(cfs.is_bypass_active());
        CHECK(info.supports_bypass);
        CHECK(info.current_slot != helix::ui::kExternalSpoolSlot);
    }
}

TEST_CASE("CFS calls a printer single-spool only once the bus and printer.cfg have settled it",
          "[ams][cfs][bypass][1904][1933]") {
    // Cfg: what printer.cfg's address table has answered before the first frame.
    enum class Cfg { Unit, NoUnit, NoTable, Pending, NeverAsked };
    enum class Ev {
        Nothing,
        Startup,      // K2 Plus boot frame
        EmptyConnect, // empty bus, state "connect"
        Empty,        // empty bus
        Bare,         // empty bus, no state
        Disconnect,
        Connect,
        UnitAnswers,
        Settle,
        CfgNoUnit,
        CfgUnit
    };
    struct Step {
        Ev ev;
        bool single;
    };
    struct Row {
        const char* name;
        Cfg cfg;
        std::vector<Step> steps;
    };
    const Row row = GENERATE(
        Row{"before any box frame", Cfg::NoTable, {{Ev::Nothing, false}}},
        Row{"boot frame, then the unit answers",
            Cfg::NoTable,
            {{Ev::EmptyConnect, false}, {Ev::Nothing, false}, {Ev::UnitAnswers, false}}},
        Row{"boot frame, then disconnect",
            Cfg::NoTable,
            {{Ev::EmptyConnect, false}, {Ev::Disconnect, true}, {Ev::Connect, false}}},
        Row{"a box state without a value", Cfg::NeverAsked, {{Ev::Bare, false}}},
        Row{"registered unit waits out the boot-time empty bus",
            Cfg::Unit,
            {{Ev::Startup, false},
             {Ev::Disconnect, false},
             {Ev::UnitAnswers, false},
             {Ev::Connect, false},
             {Ev::Settle, false}}},
        Row{"empty address table", Cfg::NoUnit, {{Ev::Startup, false}, {Ev::Disconnect, true}}},
        Row{"no address table", Cfg::NoTable, {{Ev::Startup, false}, {Ev::Disconnect, true}}},
        Row{"registered unit that never answers",
            Cfg::Unit,
            {{Ev::Startup, false},
             {Ev::Disconnect, false},
             {Ev::Settle, true},
             {Ev::UnitAnswers, false}}},
        Row{"printer.cfg answers no unit",
            Cfg::Pending,
            {{Ev::Empty, false}, {Ev::CfgNoUnit, true}}},
        Row{"printer.cfg names a unit", Cfg::Pending, {{Ev::Empty, false}, {Ev::CfgUnit, false}}},
        Row{"printer.cfg never answers", Cfg::Pending, {{Ev::Empty, false}, {Ev::Settle, true}}});
    INFO(row.name);

    helix::test::StartedBackend<CfsRemapHelper> cfs;
    if (row.cfg == Cfg::Unit) {
        CfsTestAccess::answer_unit_registration(cfs, registered_unit_settings());
    } else if (row.cfg == Cfg::NoUnit) {
        CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
    } else if (row.cfg == Cfg::NoTable) {
        CfsTestAccess::answer_unit_registration(cfs, json::object());
    } else if (row.cfg == Cfg::Pending) {
        CfsTestAccess::await_unit_registration(cfs);
    }
    auto box = [&](const json& b) { cfs.fire_status(make_cfs_notification(b)); };

    for (size_t i = 0; i < row.steps.size(); ++i) {
        const Step& step = row.steps[i];
        CAPTURE(i);
        if (step.ev == Ev::Startup) {
            box(k2_plus_startup_box());
        } else if (step.ev == Ev::EmptyConnect) {
            json boot = make_empty_bus_box();
            boot["state"] = "connect";
            box(boot);
        } else if (step.ev == Ev::Empty) {
            box(make_empty_bus_box());
        } else if (step.ev == Ev::Bare) {
            json bare = make_empty_bus_box();
            bare.erase("state");
            box(bare);
        } else if (step.ev == Ev::Disconnect) {
            box(json{{"state", "disconnect"}});
        } else if (step.ev == Ev::Connect) {
            box(json{{"state", "connect"}});
        } else if (step.ev == Ev::UnitAnswers) {
            box(json{{"T1", k2_plus_t1_connected()}});
            REQUIRE_FALSE(cfs.get_system_info().units.empty());
        } else if (step.ev == Ev::Settle) {
            CfsTestAccess::expire_unit_settle(cfs);
        } else if (step.ev == Ev::CfgNoUnit) {
            CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
        } else if (step.ev == Ev::CfgUnit) {
            CfsTestAccess::answer_unit_registration(cfs, registered_unit_settings());
        }
        feed_toolhead_filament(cfs);

        if (!step.single) {
            check_not_single_spool(cfs);
            continue;
        }
        const auto info = cfs.get_system_info();
        CHECK(info.external_spool_only);
        CHECK_FALSE(info.supports_bypass);
        CHECK(cfs.is_bypass_active());
        CHECK(info.current_slot == helix::ui::kExternalSpoolSlot);
    }
}

TEST_CASE("CFS settle time running out selects the external spool with no frame after it",
          "[ams][cfs][bypass][1904][1933]") {
    helix::test::StartedBackend<CfsRemapHelper> cfs;
    CfsTestAccess::answer_unit_registration(cfs, registered_unit_settings());
    cfs.fire_status(make_cfs_notification(k2_plus_startup_box()));
    cfs.fire_status(make_cfs_notification(json{{"state", "disconnect"}}));
    feed_toolhead_filament(cfs);

    CfsTestAccess::expire_unit_settle(cfs);
    CHECK(cfs.is_bypass_active());

    // A unit answering late takes over again, bypass still offered.
    cfs.fire_status(make_cfs_notification(json{{"T1", k2_plus_t1_connected()}}));
    CHECK(cfs.get_system_info().supports_bypass);
}

TEST_CASE("CFS with no registered unit stays single-spool across Refresh RFID",
          "[ams][cfs][bypass][1904][1933]") {
    // The action re-queries the box; that is not a new session, so it may not
    // reopen the settle window or fetch the configfile again.
    helix::test::StartedBackend<UnansweredClientCfs> cfs;
    auto& client = cfs.wire().fake_client();

    REQUIRE(configfile_queries(client) == 1);
    CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    REQUIRE(cfs.get_system_info().external_spool_only);

    REQUIRE(cfs.execute_device_action("refresh_rfid", std::any{}).result == AmsResult::SUCCESS);
    // The re-query's answer arrives as a full box frame.
    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    CHECK(cfs.get_system_info().external_spool_only);
    CHECK(configfile_queries(client) == 1);
}

TEST_CASE("CFS with no registered unit stays single-spool across a Klipper restart",
          "[ams][cfs][bypass][1904][1933]") {
    helix::test::StartedBackend<UnansweredClientCfs> cfs;
    auto& client = cfs.wire().fake_client();
    CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    feed_toolhead_filament(cfs);
    REQUIRE(cfs.get_system_info().external_spool_only);
    REQUIRE(cfs.get_system_info().current_slot == helix::ui::kExternalSpoolSlot);

    auto check_single_spool = [&cfs] {
        const auto info = cfs.get_system_info();
        CHECK(info.external_spool_only);
        CHECK_FALSE(info.supports_bypass);
        CHECK(info.current_slot == helix::ui::kExternalSpoolSlot);
    };

    // The configfile is asked again, and the frames of a Klipper start arrive
    // before it answers: the box "None", then "disconnect".
    cfs.on_klipper_restarted();
    CHECK(configfile_queries(client) == 2);
    cfs.fire_status(make_cfs_notification(k2_plus_startup_box()));
    feed_toolhead_filament(cfs);
    check_single_spool();
    cfs.fire_status(make_cfs_notification(json{{"state", "disconnect"}}));
    check_single_spool();

    CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
    check_single_spool();
}

TEST_CASE("CFS with a registered unit gets a new settle window on a Klipper restart",
          "[ams][cfs][bypass][1904][1933]") {
    helix::test::StartedBackend<UnansweredClientCfs> cfs;
    auto& client = cfs.wire().fake_client();
    CfsTestAccess::answer_unit_registration(cfs, registered_unit_settings());
    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    CfsTestAccess::expire_unit_settle(cfs);
    REQUIRE(cfs.get_system_info().external_spool_only);

    // A SAVE_CONFIG restart may come with the unit plugged back in.
    cfs.on_klipper_restarted();
    CHECK(configfile_queries(client) == 2);
    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    CHECK_FALSE(cfs.get_system_info().external_spool_only);

    SECTION("the unit answering ends the wait") {
        cfs.fire_status(make_cfs_notification(json{{"T1", k2_plus_t1_connected()}}));
        check_not_single_spool(cfs);
    }
    SECTION("the new window running out ends it single-spool again") {
        CfsTestAccess::expire_unit_settle(cfs);
        CHECK(cfs.get_system_info().external_spool_only);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "CFS bypass setters refuse an empty bus, forced controls included",
                 "[ams][cfs][bypass][1904]") {
    helix::test::ForceBypassControlsGuard force;
    REQUIRE(SettingsManager::instance().get_ams_force_bypass_controls());
    helix::test::StartedBackend<CfsRemapHelper> cfs;
    CfsTestAccess::answer_unit_registration(cfs, json::object());
    cfs.fire_status(make_cfs_notification(make_empty_bus_box()));
    REQUIRE(cfs.get_system_info().external_spool_only);
    CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);
    cfs.fire_status(json{{"params", json::array({json::object(), 0})}});
    REQUIRE(cfs.get_system_info().current_slot == helix::ui::kExternalSpoolSlot);

    CHECK(cfs.enable_bypass().result == AmsResult::NOT_SUPPORTED);
    CHECK(cfs.disable_bypass().result == AmsResult::NOT_SUPPORTED);
    CHECK(cfs.captured.empty());
    CHECK_FALSE(CfsTestAccess::bypass_declared(cfs));
}

TEST_CASE("CFS flat: runout.chain is the loaded slot's backup edge",
          "[ams][cfs][flat][endless_spool][1464]") {
    using On = EndlessSpoolEnabled;
    struct Row {
        const char* name;
        const char* patch; // fields of the second frame
        bool whole;        // false = the patch is the whole frame
        int slot, backup;  // slot -1 = no relation at all
        On enabled;
    };
    const Row row =
        GENERATE(Row{"the chain head backs the loaded slot", "{}", true, 0, 1, On::On},
                 Row{"runout alone, bays from before",
                     R"({"runout": {"chain": [3], "loaded_slot": 0}})", false, 0, 3, On::On},
                 Row{"a delta omitting runout keeps it", R"({"temp_c": 24})", false, 0, 1, On::On},
                 Row{"only the head is a backup",
                     R"({"runout": {"chain": [0, 3], "loaded_slot": 2}})", true, 2, 0, On::On},
                 Row{"runout null", R"({"runout": null, "loaded_slot": -1})", true, -1, -1, On::On},
                 Row{"empty chain", R"({"runout": {"chain": [], "loaded_slot": 0}})", true, -1, -1,
                     On::OnWithoutBackup},
                 Row{"swap disabled", R"({"runout_swap_enabled": false})", true, -1, -1, On::Off},
                 Row{"head names no bay", R"({"runout": {"chain": [9], "loaded_slot": 0}})", true,
                     -1, -1, On::On},
                 Row{"head is itself", R"({"runout": {"chain": [0], "loaded_slot": 0}})", true, -1,
                     -1, On::On},
                 Row{"head not a number", R"({"runout": {"chain": ["1"], "loaded_slot": 0}})", true,
                     -1, -1, On::On});
    INFO(row.name);

    helix::test::StartedBackend<CfsRemapHelper> backend;
    backend.fire_status(make_cfs_notification(make_flat_fork_box()));
    json frame = row.whole ? make_flat_fork_box() : json::object();
    frame.update(json::parse(row.patch, nullptr, false));
    REQUIRE_NOTHROW(backend.fire_status(make_cfs_notification(frame)));

    const auto caps = backend.get_endless_spool_capabilities();
    const auto cfg = backend.get_endless_spool_config();
    CHECK(caps.available());
    CHECK(caps.enabled == row.enabled);
    // With no backup to show, this keeps the UI from claiming that no lanes match.
    if (row.enabled == On::OnWithoutBackup) {
        CHECK(caps.backup_loaded_only);
    }
    CHECK(cfg.empty() == (row.slot < 0));
    for (int slot = 0; slot < 4; ++slot) {
        INFO("slot " << slot);
        CHECK(endless_spool_backup_for(cfg, slot) == (slot == row.slot ? row.backup : -1));
    }

    // A stock frame drops the fork-era chain.
    backend.fire_status(make_cfs_notification(make_runout_box(0)));
    CHECK(backend.get_endless_spool_config().empty());
}

TEST_CASE("CFS flat: payload slot indices are the bays across a box gap",
          "[ams][cfs][flat][endless_spool][1464]") {
    const json box = make_gapped_fork_box();
    helix::test::StartedBackend<CfsRemapHelper> backend;
    backend.fire_status(make_cfs_notification(box));

    CHECK(backend.get_system_info().current_slot == 6);
    const auto cfg = backend.get_endless_spool_config();
    CHECK(endless_spool_backup_for(cfg, 6) == 8);
    CHECK(endless_spool_backup_for(cfg, 2) == -1);

    SECTION("the external entry still reads as bypass") {
        json bypass = box;
        bypass["loaded_slot"] = 12;
        bypass["runout"] = nullptr;
        backend.fire_status(make_cfs_notification(bypass));
        CHECK(backend.get_system_info().current_slot == -2);
    }
}

TEST_CASE("CFS fork: commands name the firmware slot, or are refused",
          "[ams][cfs][fork][select_slot][1464]") {
    enum class Act { Load, Change, External, Write, Clear };
    struct Row {
        const char* name;
        int revision;        // 0 = not published
        int mapping_version; // 0 = not published
        bool delta_after;    // a frame without the version fields follows
        Act act;
        int slot;
        const char* sent; // nullptr = refused, nothing sent
    };
    const Row row = GENERATE(
        Row{"load", 0, 0, false, Act::Load, 7, "T7"},
        Row{"swap", 0, 0, false, Act::Change, 8, "T8"},
        Row{"external", 0, 0, false, Act::External, -2, "T12"},
        Row{"revision 2 load", 2, 0, false, Act::Load, 7, "BOX_SELECT_SLOT SLOT=7"},
        Row{"revision 2 swap", 2, 0, false, Act::Change, 8, "BOX_SELECT_SLOT SLOT=8"},
        Row{"revision 2 external", 2, 0, false, Act::External, -2, "BOX_SELECT_SLOT SLOT=12"},
        Row{"print mapping 1", 0, 1, false, Act::Load, 7, "BOX_SELECT_SLOT SLOT=7"},
        Row{"a delta keeps the capability", 2, 0, true, Act::Load, 7, "BOX_SELECT_SLOT SLOT=7"},
        Row{"slot clear", 0, 0, false, Act::Clear, 6, "_BOX_SLOT_CLEAR SLOT=6"},
        Row{"load an unreported bay", 0, 0, false, Act::Load, 2, nullptr},
        Row{"swap to an unreported bay", 0, 0, false, Act::Change, 1, nullptr},
        Row{"clear an unreported bay", 0, 0, false, Act::Clear, 2, nullptr});
    INFO(row.name);

    helix::test::StartedBackend<CfsRemapHelper> backend;
    json box = make_gapped_fork_box();
    if (row.revision) {
        box["api_revision"] = row.revision;
    }
    if (row.mapping_version) {
        box["print_mapping_version"] = row.mapping_version;
    }
    if (row.act == Act::External) {
        box["loaded_slot"] = -1;
        box["runout"] = nullptr;
    }
    backend.fire_status(make_cfs_notification(box));
    if (row.delta_after) {
        backend.fire_status(make_cfs_notification(json{{"temp_c", 25}}));
    }

    if (row.act == Act::Clear) {
        // The box's clear goes out with the cleared edit; Clear Spool on the lane writes
        // nothing to the box.
        if (row.sent) {
            backend.push(row.slot, "", "", "", kAmsDefaultSlotColor);
            CHECK(backend.captured == std::vector<std::string>{row.sent});
        } else {
            static_cast<helix::AmsBackend&>(backend).clear_slot_override(row.slot);
            CHECK(backend.captured.empty());
        }
        return;
    }
    const AmsError err = row.act == Act::Load     ? backend.load_filament(row.slot)
                         : row.act == Act::Change ? backend.change_tool(row.slot)
                                                  : backend.enable_bypass();
    if (!row.sent) {
        CHECK(err.result == AmsResult::INVALID_SLOT);
        CHECK(backend.dispatched.empty());
        if (row.act == Act::Change) {
            CHECK(err.technical_msg == "Slot 1 not known to the box firmware");
        }
        return;
    }
    REQUIRE(err.success());
    CHECK(backend.dispatched == std::vector<std::string>{row.sent});
}

// The fork's box.py registers NOZZLE_CLEAN and no error-clear, error-resume
// or tag re-read command (Jacob10383/k2-plus-custom-firmware extras/box.py).
TEST_CASE("CFS fork: buttons send only commands the fork registers", "[ams][cfs][fork]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;
    backend.fire_status(make_cfs_notification(make_flat_fork_box()));
    backend.captured.clear();

    SECTION("Reset is not offered and sends no stock error clear") {
        CHECK_FALSE(backend.reset_available());
        CHECK(backend.reset().result == AmsResult::NOT_SUPPORTED);
        CHECK(backend.captured.empty());
    }
    SECTION("Recover resumes through RESUME") {
        REQUIRE(backend.recover().success());
        CHECK(backend.captured == std::vector<std::string>{"RESUME"});
    }
    SECTION("Clean Nozzle sends the fork's NOZZLE_CLEAN") {
        REQUIRE(find_action(backend, "nozzle_clean").has_value());
        REQUIRE(backend.execute_device_action("nozzle_clean", {}).success());
        CHECK(backend.captured == std::vector<std::string>{"NOZZLE_CLEAN"});
    }
    SECTION("Refresh RFID is not offered") {
        CHECK_FALSE(find_action(backend, "refresh_rfid").has_value());
    }
}

namespace {

/// A revision 2 Fork frame whose boxes[] lists @p online per address.
json fork_frame_with_links(const std::vector<std::pair<int, bool>>& online) {
    std::vector<int> addresses;
    json boxes = json::array();
    for (const auto& [address, up] : online) {
        addresses.push_back(address);
        boxes.push_back({{"address", address}, {"online", up}, {"temp_c", up ? json(24) : json()}});
    }
    json box = make_fork_box_with_boxes(addresses);
    box["api_revision"] = 2;
    box["boxes"] = boxes;
    return box;
}

/// The Communication Test's box query, answered by the test.
const helix::test::FakeMoonrakerClient::RpcCall*
comm_test_query(helix::test::FakeMoonrakerClient& client) {
    const helix::test::FakeMoonrakerClient::RpcCall* found = nullptr;
    for (const auto& call : client.rpc_calls) {
        if (call.method == "printer.objects.query" && call.params.contains("objects") &&
            call.params["objects"].contains("box") && call.params["objects"].size() == 1) {
            found = &call;
        }
    }
    return found;
}

} // namespace

TEST_CASE("CFS comm test verdict reads each box's link", "[ams][cfs][fork][comm_test]") {
    json box = fork_frame_with_links({{1, true}, {2, true}});

    SECTION("every box answering passes") {
        const AmsError v = AmsBackendCfs::comm_test_verdict(box);
        CHECK(v.result == AmsResult::SUCCESS);
        CHECK(v.user_msg == "Communication test passed");
    }
    SECTION("a box not answering fails and is named") {
        box["boxes"][1]["online"] = false;
        const AmsError v = AmsBackendCfs::comm_test_verdict(box);
        CHECK(v.result == AmsResult::NOT_CONNECTED);
        CHECK(v.user_msg == "Communication test failed");
        CHECK(v.suggestion.find("CFS Unit 2") != std::string::npos);
        CHECK(v.suggestion.find("CFS Unit 1") == std::string::npos);
    }
    SECTION("no box found on the bus fails") {
        box["boxes"] = json::array();
        CHECK(AmsBackendCfs::comm_test_verdict(box).result == AmsResult::NOT_CONNECTED);
    }
    SECTION("no status to judge by is not a pass") {
        for (const char* flag : {"data_ready", "driver_ready"}) {
            CAPTURE(flag);
            json unready = box;
            unready[flag] = false;
            CHECK(AmsBackendCfs::comm_test_verdict(unready).result == AmsResult::WRONG_STATE);
        }
        json no_boxes = box;
        no_boxes.erase("boxes");
        CHECK(AmsBackendCfs::comm_test_verdict(no_boxes).result == AmsResult::WRONG_STATE);
    }
}

TEST_CASE("CFS comm test is offered only where the firmware reports each box's link",
          "[ams][cfs][fork][comm_test]") {
    enum class Frame { Links, NoBoxes, NoUnitList, Stock };
    const Frame kind = GENERATE(Frame::Links, Frame::NoBoxes, Frame::NoUnitList, Frame::Stock);
    CAPTURE(static_cast<int>(kind));

    helix::test::StartedBackend<CfsRemapHelper> backend;
    if (kind != Frame::Stock) {
        json frame =
            kind == Frame::NoBoxes ? make_flat_fork_box() : fork_frame_with_links({{1, true}});
        if (kind == Frame::NoUnitList) {
            frame.erase("boxes");
        }
        backend.fire_status(make_cfs_notification(frame));
    } else {
        CHECK(find_action(backend, "refresh_rfid").has_value());
    }
    CHECK(find_action(backend, "comm_test").has_value() == (kind == Frame::Links));
}

TEST_CASE("CFS comm test reports the printer's answer", "[ams][cfs][fork][comm_test]") {
    helix::test::StartedBackend<CfsRemapHelper> fork;
    fork.fire_status(make_cfs_notification(fork_frame_with_links({{1, true}, {2, true}})));
    auto& client = fork.wire().fake_client();

    // The settings button, which wants no verdict, asks the printer too.
    REQUIRE(fork.execute_device_action("comm_test", {}).success());
    CHECK(comm_test_query(client) != nullptr);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    std::optional<AmsError> answer;
    REQUIRE(fork.run_device_action("comm_test", {}, [&answer](const AmsError& r) { answer = r; })
                .success());
    const auto* query = comm_test_query(client);
    REQUIRE(query != nullptr);
    // Nothing is reported before the printer answers.
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE_FALSE(answer.has_value());

    SECTION("a fresh reading with a box gone quiet fails, though the last frame said online") {
        json reply = fork_frame_with_links({{1, true}, {2, false}});
        query->success_cb(json{{"result", {{"status", {{"box", reply}}}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
        REQUIRE(answer.has_value());
        CHECK(answer->result == AmsResult::NOT_CONNECTED);
    }
    SECTION("no answer is its own result") {
        MoonrakerError err;
        err.type = MoonrakerErrorType::TIMEOUT;
        err.message = "timed out";
        query->error_cb(err);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        REQUIRE(answer.has_value());
        CHECK(answer->result == AmsResult::TIMEOUT);
        CHECK(answer->user_msg == "No answer from the CFS");
    }
}

TEST_CASE("CFS fork: the print map replaces a pending one and is no tool table write",
          "[ams][cfs][fork][print_map][1464]") {
    CHECK(AmsBackendCfs::print_map_gcode({0, 1, 2}, {{0, 5}}) == "BOX_PRINT_MAP MAP=0:5,1:1,2:2");
    CHECK(AmsBackendCfs::print_map_gcode({}, {{3, 9}, {1, 6}}) == "BOX_PRINT_MAP MAP=1:6,3:9");
    CHECK(AmsBackendCfs::print_map_gcode({0}, {{0, 2}, {3, 1}}) == "BOX_PRINT_MAP MAP=0:2");
    CHECK(AmsBackendCfs::print_map_gcode({}, {}).empty());
    CHECK(AmsBackendCfs::print_map_gcode({0}, {{0, helix::ui::kExternalSpoolSlot}}) ==
          "BOX_PRINT_MAP MAP=0:0");

    helix::test::StartedBackend<CfsRemapHelper> backend;
    json box = make_gapped_fork_box();
    box["api_revision"] = 4;
    backend.fire_status(make_cfs_notification(box));
    CHECK(helix::printer::can_remap(backend));
    CHECK_FALSE(helix::printer::remap_is_persistent(backend.get_remap_strategy()));
    REQUIRE(backend.build_preprint_gcode({0, 1}, {{0, 9}, {1, 10}}) ==
            "BOX_PRINT_MAP MAP=0:9,1:10");
    CHECK(backend.build_preprint_gcode({0, 1}, {}) == "BOX_PRINT_MAP MAP=0:0,1:1");
    CHECK(backend.can_set_tool_mapping(0, 5).result == AmsResult::NOT_SUPPORTED);

    // Without the pre-print send there is no remap at all.
    backend.fire_status(make_cfs_notification(make_flat_fork_box()));
    box["api_revision"] = 1;
    backend.fire_status(make_cfs_notification(box));
    CHECK_FALSE(helix::printer::can_remap(backend));
    CHECK(backend.set_tool_mapping(0, 1).result == AmsResult::NOT_SUPPORTED);
    CHECK(backend.captured.empty());

    // A box that turns stock drops the fork's strategy.
    backend.fire_status(make_cfs_notification(make_cfs_status_json()["box"]));
    CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
    CHECK_FALSE(backend.requires_preprint_send());
}
