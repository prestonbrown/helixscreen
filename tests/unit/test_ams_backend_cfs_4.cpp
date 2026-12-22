// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/notice_capture.h"
#include "ams_backend_cfs_split_common.h"
#include "printer_motion_state.h"

TEST_CASE("CFS defers the insert probe while the box or a print is busy",
          "[ams][cfs][presence][probe_on_insert][1387]") {
    struct Row {
        const char* name;
        bool print_holds; // false = the box latched runout
        bool emptied;     // the bay empties before the machine frees up
    };
    const Row row =
        GENERATE(Row{"runout latched", false, false},
                 Row{"runout latched, bay emptied", false, true}, Row{"paused print", true, false});
    INFO(row.name);

    helix::test::StartedBackend<CfsLifecycleHelper> backend;
    auto poll = [&backend](const json& box) {
        backend.fire_status(make_cfs_notification(box));
        helix::ui::UpdateQueue::instance().drain();
    };
    const json empty_b =
        make_unit_box_explicit({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"},
                               {"unknown", "none", "none", "none"}, {"100", "-1", "-1", "-1"});
    const json b_in = make_unit_box_explicit(
        {"101001", "unknown", "-1", "-1"}, {"0FFFFFF", "0000000", "-1", "-1"},
        {"unknown", "unknown", "none", "none"}, {"100", "-1", "-1", "-1"});
    auto busy = [&](bool on) {
        if (row.print_holds) {
            helix::test::set_wire_state(backend.state, on ? helix::PrintJobState::PAUSED
                                                          : helix::PrintJobState::STANDBY);
            helix::ui::UpdateQueue::instance().drain();
        }
    };

    poll(empty_b); // seeds occupancy without probing
    backend.captured.clear();
    busy(true);
    json inserted = b_in;
    inserted["filament_useup"] = row.print_holds ? 0 : 1;
    poll(inserted);
    CHECK(backend.captured.empty()); // deferred, not dropped

    busy(false);
    if (row.emptied) {
        poll(empty_b);
        CHECK(backend.captured.empty());
    }
    poll(b_in);
    poll(b_in);
    CHECK(backend.captured == std::vector<std::string>{"BOX_INFO_REFRESH ADDR=1 NUM=2"});
}

// The give-up lines BOX_CHECK_MATERIAL_REFILL prints, each naming its cause.
// Matching is by fragment, not sentence: these are untranslated literals from one
// firmware build and the surrounding words are the least durable part. "no auto
// refill" (the 2.3.5.34 box_wrapper's terse form) shares no fragment with the
// long form. "no tray with ingredients found" means a same_material group exists
// but every member is empty (docs/devel/printer-research/CREALITY_CFS_K1_INTERNALS.md),
// so it says to load one, not to buy matching filament; like the other strong
// matches it needs no box latch, so a fresh backend classifies it.
TEST_CASE("CFS runout: each give-up wording raises one runout fault naming its cause",
          "[ams][cfs][968][1250]") {
    struct Row {
        const char* line;
        const char* detail_has;
        const char* raw;
        const char* detail_lacks;
    };
    const Row rows[] = {
        {"// disable material automatic refill", "Auto-Refill is off",
         "disable material automatic refill", nullptr},
        {"// no auto refill", "Auto-Refill is off", "no auto refill", nullptr},
        {"// no tray with ingredients found", "empty", "no tray with ingredients found",
         "no matching spool"},
        {"// No tray with ingredients found!", "empty", nullptr, nullptr},
        {"// There are no identical supplies available!", "no matching spool", nullptr, nullptr},
        {"// Material automatic refill is disabled", "Auto-Refill is off", nullptr, nullptr},
        {"no identical supplies", "no matching spool", "no identical supplies", nullptr},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.line) {
            CfsRemapHelper backend;
            auto ev = backend.classify_error(r.line, paused_ctx());
            REQUIRE(ev.has_value());
            CHECK(ev->source == helix::ErrorSource::CFS);
            CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
            CHECK(ev->sticky);
            CHECK(ev->title == std::string("Filament runout"));
            CHECK(ev->detail.find(r.detail_has) != std::string::npos);
            if (r.detail_lacks) {
                CHECK(ev->detail.find(r.detail_lacks) == std::string::npos);
            }
            if (r.raw) {
                CHECK(ev->raw_detail == r.raw);
            }
            REQUIRE(ev->recovery_actions.size() == 2);
            CHECK(ev->recovery_actions[0].gcode == "RESUME");
            CHECK(ev->recovery_actions[1].gcode == "BOX_ERROR_CLEAR");
            // Resume extrudes, so it waits for heat; the clear is state only.
            CHECK(ev->recovery_actions[0].needs_hot_nozzle);
            CHECK_FALSE(ev->recovery_actions[1].needs_hot_nozzle);
        }
    }
}

// Post-operation phase verification (#968)
//
// The BOX_* primitives record and queue failures instead of raising at the
// failing command, so a load that never fed filament still drains the script
// and reports success at every RPC layer. These pin the rule that reads the
// one independent physical witness we have: the toolhead filament switch.

// A load must end with filament at the switch and a bay unload without it. A
// bypass unload has no lane: QUIT_MATERIAL and our fallback pull ~10 mm to clear
// the melt zone and leave the user to pull the rest, so filament still at the
// switch is its success; the exemption never covers a load. Until the switch has
// taken a reading (filament_detected is null at first, and absent on a printer
// without one) the stored value is a default, not an observation, so nothing is
// claimed either way. Synthesized sub-phases and non-material actions have no
// filament end-state contract and are never judged.
TEST_CASE("CFS phase verify judges load and unload by the toolhead switch",
          "[ams][cfs][968][bypass]") {
    using V = AmsBackendCfs::PhaseVerdict;
    struct Row {
        AmsAction op;
        bool sensor_ever_read;
        bool filament_at_end;
        bool bypass_unload;
        V verdict;
    };
    const Row rows[] = {
        // The #968 failure: script drained clean, nozzle still empty.
        {AmsAction::LOADING, true, false, false, V::LoadDidNotReachNozzle},
        {AmsAction::LOADING, true, true, false, V::Ok},
        {AmsAction::UNLOADING, true, true, false, V::UnloadLeftFilament},
        {AmsAction::UNLOADING, true, false, false, V::Ok},
        {AmsAction::UNLOADING, true, true, true, V::Ok},
        {AmsAction::LOADING, true, false, true, V::LoadDidNotReachNozzle},
        {AmsAction::LOADING, false, false, false, V::Unverifiable},
        {AmsAction::LOADING, false, true, false, V::Unverifiable},
        {AmsAction::UNLOADING, false, true, false, V::Unverifiable},
    };
    for (const Row& r : rows) {
        CAPTURE(static_cast<int>(r.op), r.sensor_ever_read, r.filament_at_end, r.bypass_unload);
        CHECK(AmsBackendCfs::verify_phase_outcome(r.op, r.sensor_ever_read, r.filament_at_end,
                                                  r.bypass_unload) == r.verdict);
    }
    for (AmsAction op : {AmsAction::IDLE, AmsAction::CUTTING, AmsAction::PURGING,
                         AmsAction::SELECTING, AmsAction::RESETTING, AmsAction::HEATING}) {
        CAPTURE(static_cast<int>(op));
        CHECK(AmsBackendCfs::verify_phase_outcome(op, true, false) == V::Ok);
        CHECK(AmsBackendCfs::verify_phase_outcome(op, true, true) == V::Ok);
    }
}

TEST_CASE("CFS bypass scripts use the printer's macros, else the extruder", "[ams][cfs][bypass]") {
    using V = helix::printer::CfsMacroVariant;
    const std::string head = "SAVE_GCODE_STATE NAME=helix_cfs_bypass\nBOX_GO_TO_EXTRUDE_POS\n";
    const std::string tail = "\nBOX_MOVE_TO_SAFE_POS\nRESTORE_GCODE_STATE NAME=helix_cfs_bypass";
    const std::string feed = "G91\nG0 E80 F600\nG90\nM400";
    const std::string retract = "G91\nG0 E-80 F600\nG90\nM400";

    for (V variant : {V::K2, V::K1}) {
        CHECK(AmsBackendCfs::bypass_load_gcode(variant, true) == "LOAD_MATERIAL");
        CHECK(AmsBackendCfs::bypass_load_gcode(variant, false) == head + feed + tail);
        CHECK(AmsBackendCfs::bypass_unload_gcode(variant, true) == "QUIT_MATERIAL\n" + retract);
        CHECK(AmsBackendCfs::bypass_unload_gcode(variant, false) ==
              head + "BOX_CUT_MATERIAL\nM400\n" + retract + tail);
    }
    // The bare cutter primitive strikes from wherever the toolhead stands.
    for (int idx : {0, 1, 5, 15}) {
        const std::string g = AmsBackendCfs::swap_gcode(idx, V::K2);
        INFO(g);
        CHECK(script_has_command(g, "BOX_CUT_MATERIAL"));
        CHECK_FALSE(script_has_command(g, "CR_BOX_CUT"));
        CHECK(g.find("M8200 C") == std::string::npos);
    }
    CHECK_FALSE(script_has_command(AmsBackendCfs::unload_gcode(V::K2), "CR_BOX_CUT"));
}

TEST_CASE("CFS load and unload route the external spool away from the bay scripts",
          "[ams][cfs][bypass][unclaimed_toolhead]") {
    helix::MacroParamCache::instance().clear(); // neither macro: the fallbacks
    constexpr int kExternal = helix::ui::kExternalSpoolSlot;

    struct Row {
        const char* name;
        bool fork;
        bool load;
        int slot;
        const char* has;   // in the dispatched script
        const char* lacks; // nullptr = `has` is the whole script
    };
    const Row row = GENERATE(
        Row{"K2 external load", false, true, kExternal, "G0 E80 F600", "CR_BOX_EXTRUDE"},
        Row{"K2 bay load", false, true, 0, "CR_BOX_EXTRUDE", "G0 E80"},
        Row{"K2 external unload", false, false, kExternal, "G0 E-80 F600", "CR_BOX_RETRUDE"},
        Row{"K2 bay unload", false, false, 0, "CR_BOX_RETRUDE", "G0 E-80"},
        Row{"Fork bay load", true, true, 3, "T3", nullptr},
        Row{"Fork external unload", true, false, kExternal, "BOX_UNLOAD", nullptr});
    INFO(row.name);

    helix::test::StartedBackend<CfsRemapHelper> backend;
    backend.fire_status(
        make_cfs_notification(row.fork ? make_flat_fork_box() : make_multi_unit_box(1)));
    if (!row.load) {
        CfsTestAccess::set_loaded_state(backend, true, row.slot);
    }
    REQUIRE(
        (row.load ? backend.load_filament(row.slot) : backend.unload_filament(row.slot)).result ==
        AmsResult::SUCCESS);
    REQUIRE(backend.dispatched.size() == 1);
    if (row.lacks) {
        CHECK(backend.dispatched[0].find(row.has) != std::string::npos);
        CHECK(backend.dispatched[0].find(row.lacks) == std::string::npos);
    } else {
        CHECK(backend.dispatched[0] == row.has);
    }
    if (row.load) {
        return;
    }
    const bool bypass_unload = !row.fork && row.slot == kExternal;
    CHECK(CfsTestAccess::phase_bypass_unload(backend) == bypass_unload);
    if (bypass_unload) {
        // The external spool stays in the switch, and that is not a failed unload.
        CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/true);
        CfsTestAccess::complete_action(backend);
        CHECK(backend.get_system_info().action == AmsAction::IDLE);
        CHECK(backend.get_system_info().operation_detail.empty());
    }
}

TEST_CASE("CFS clears an unclaimed toolhead with the bypass unload, not a bay script",
          "[ams][cfs][bypass][unclaimed_toolhead]") {
    helix::MacroParamCache::instance().clear();
    helix::test::StartedBackend<CfsRemapHelper> backend;
    REQUIRE(backend.can_clear_unaccounted_toolhead());
    REQUIRE(backend.unload_filament(backend.unaccounted_toolhead_clear_slot()).result ==
            AmsResult::SUCCESS);
    CHECK(backend.dispatched ==
          std::vector<std::string>{AmsBackendCfs::bypass_unload_gcode(CfsMacroVariant::K2, false)});

    // Fork routes its own unload, so the prompt offers none.
    backend.fire_status(make_cfs_notification(make_flat_fork_box()));
    CHECK_FALSE(backend.can_clear_unaccounted_toolhead());
}

TEST_CASE("CFS unload of a used-up spool still runs and its failure says to pull by hand",
          "[ams][cfs][runout]") {
    using V = helix::printer::CfsMacroVariant;
    using Verdict = AmsBackendCfs::PhaseVerdict;
    helix::MacroParamCache::instance().clear();
    const std::string generic = AmsBackendCfs::phase_verdict_message(Verdict::UnloadLeftFilament);
    const std::string by_hand =
        AmsBackendCfs::phase_verdict_message(Verdict::UnloadLeftFilament, /*spool_used_up=*/true);
    REQUIRE(by_hand != generic);

    auto* config = Config::get_instance();
    const std::string type_path = config->df() + "type";
    const std::string saved_type = config->get<std::string>(type_path, "");

    for (V variant : {V::K2, V::K1}) {
        const std::string name = variant == V::K1 ? "K1" : "K2";
        // The dialect comes from the printer type the backend is built under.
        config->set<std::string>(type_path, variant == V::K1 ? "Creality K1C" : "Creality K2 Plus");
        CfsOverrideRig<HeldAckCfs> rig("cfs_useup_unload_" + name);
        HeldAckCfs& backend = *rig.backend;
        // A homed printer sends the script without a G28 ahead of it.
        lv_subject_set_string(rig.state.motion_state().get_homed_axes_subject(), "xyz");
        const auto box = [&rig](int useup) {
            rig.poll(make_runout_seated_box(useup, /*active=*/"A"));
        };
        const auto switch_reads = [&rig](bool detected) {
            rig.backend->fire_status(json{
                {"filament_switch_sensor filament_sensor", {{"filament_detected", detected}}}});
        };
        // What the Filament panel shows: AmsState syncs it only on a backend event,
        // so a settle that emits none leaves the panel on the running action.
        const auto shown = [] {
            helix::ui::UpdateQueue::instance().drain_until_empty();
            return static_cast<AmsAction>(
                lv_subject_get_int(helix::AmsState::instance().get_ams_action_subject()));
        };
        box(/*useup=*/0);
        switch_reads(true);
        REQUIRE(backend.get_system_info().current_slot == 0);
        REQUIRE(backend.get_system_info().filament_loaded);

        SECTION("a used-up spool still sends the unload script, " + name) {
            // filament_useup can be stale (it survives until a successful
            // extrude), so it never stops an unload.
            box(/*useup=*/1);
            REQUIRE(backend.unload_filament(0).result == AmsResult::SUCCESS);
            CHECK(backend.sent == std::vector<std::string>{AmsBackendCfs::unload_gcode(variant)});

            // The retract could not reach the strand: the switch still reads
            // filament, and the fault says to remove it by hand.
            backend.ack();
            const AmsSystemInfo info = backend.get_system_info();
            CHECK(info.action == AmsAction::ERROR);
            CHECK(info.operation_detail == by_hand);

            // Pulling it out by hand resolves the fault like any other.
            switch_reads(false);
            CHECK(backend.get_system_info().action == AmsAction::IDLE);
        }

        // The endings are the same code on both dialects; only the script differs.
        if (variant == V::K1) {
            continue;
        }

        SECTION("a failed unload without a used-up spool keeps the generic message, " + name) {
            REQUIRE(backend.unload_filament(0).result == AmsResult::SUCCESS);
            CHECK(backend.sent == std::vector<std::string>{AmsBackendCfs::unload_gcode(variant)});
            backend.ack();
            const AmsSystemInfo info = backend.get_system_info();
            CHECK(info.action == AmsAction::ERROR);
            CHECK(info.operation_detail == generic);
            CHECK(shown() == AmsAction::ERROR);
        }

        SECTION("a used-up spool whose unload cleared the switch raises nothing, " + name) {
            box(/*useup=*/1);
            REQUIRE(backend.unload_filament(0).result == AmsResult::SUCCESS);
            switch_reads(false);
            REQUIRE(shown() != AmsAction::IDLE);
            backend.ack();
            CHECK(backend.get_system_info().action == AmsAction::IDLE);
            CHECK_FALSE(backend.current_error().has_value());
            CHECK(shown() == AmsAction::IDLE);
        }

        SECTION("a script Klipper rejects ends the unload with no ERROR left standing, " + name) {
            // Klipper's coded `!!` raise is the report; the box clears with
            // BOX_ERROR_CLEAR, so the app holds nothing for Reset to clear.
            REQUIRE(backend.unload_filament(0).result == AmsResult::SUCCESS);
            REQUIRE(shown() != AmsAction::IDLE);
            backend.reject();
            CHECK(backend.get_system_info().action == AmsAction::IDLE);
            CHECK(shown() == AmsAction::IDLE);
            CHECK(backend.get_system_info().operation_detail.empty());
        }
    }
    config->set<std::string>(type_path, saved_type);
}

namespace {

/// A started CFS standing in a phase fault: ERROR, with the gcode history clear.
template <typename Backend> void raise_phase_fault(Backend& backend) {
    CfsTestAccess::force_phase_intent(backend, AmsAction::LOADING);
    CfsTestAccess::set_filament_sensor(backend, true, false);
    CfsTestAccess::complete_action(backend);
    REQUIRE(backend.get_system_info().action == AmsAction::ERROR);
    backend.captured.clear();
}

} // namespace

TEST_CASE("CFS phase verify: a failed load raises one fault until something clears it",
          "[ams][cfs][968][clear_fault]") {
    enum class Way { Reset, NewOperation, FilamentArrives };
    const Way way = GENERATE(Way::Reset, Way::NewOperation, Way::FilamentArrives);
    CAPTURE(static_cast<int>(way));

    helix::test::StartedBackend<CfsRemapHelper> backend;
    CHECK_FALSE(backend.current_error().has_value());
    raise_phase_fault(backend);

    const auto ev = backend.current_error();
    REQUIRE(ev.has_value());
    CHECK(ev->source == helix::ErrorSource::CFS);
    CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
    CHECK(ev->detail.find("did not reach") != std::string::npos);
    REQUIRE(ev->recovery_actions.size() == 1);
    CHECK(ev->recovery_actions[0].gcode == AmsBackendCfs::reset_gcode());
    CHECK_FALSE(ev->recovery_actions[0].needs_hot_nozzle);

    backend.fire_status(toolhead_sensor_frame(false));
    CHECK(backend.get_system_info().action == AmsAction::ERROR);
    REQUIRE(backend.current_error().has_value());
    REQUIRE_FALSE(backend.get_system_info().operation_detail.empty());
    backend.captured.clear();

    if (way == Way::Reset) {
        // Reset sends nothing, so it cannot cancel a print. Cancel does.
        CHECK(backend.clear_fault(0).success());
        CHECK(backend.clear_fault(-1).success());
        CHECK(backend.captured.empty());
        CHECK(backend.get_system_info().operation_detail.empty());
        backend.fire_status(toolhead_sensor_frame(false));
        helix::test::StartedBackend<CfsRemapHelper> canceller;
        raise_phase_fault(canceller);
        REQUIRE(canceller.cancel().success());
        CHECK(canceller.captured == std::vector<std::string>{"CANCEL_PRINT"});
    } else if (way == Way::NewOperation) {
        CfsTestAccess::force_phase_intent(backend, AmsAction::LOADING);
    } else {
        backend.fire_status(toolhead_sensor_frame(true));
    }
    CHECK_FALSE(backend.current_error().has_value());
    CHECK(backend.get_system_info().action ==
          (way == Way::NewOperation ? AmsAction::LOADING : AmsAction::IDLE));
}

TEST_CASE("CFS cancel counts as a cancel the screen sent, for the print outcome",
          "[ams][cfs][telemetry]") {
    auto& tm = TelemetryManager::instance();
    helix::test::StartedBackend<CfsRemapHelper> backend;
    raise_phase_fault(backend);
    const auto before = tm.print_cancels_requested();
    REQUIRE(backend.cancel().success());
    CHECK(tm.print_cancels_requested() == before + 1);
}

TEST_CASE("CFS phase verify: clearing the toolhead by hand retires an unload fault",
          "[ams][cfs][968][i18n]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;

    // Raised in one language, retired in another: the fault text is a catalog
    // key, so the shown text follows the switch and the retire still matches it.
    std::optional<ScopedLanguage> lang(std::in_place, "de");
    CfsTestAccess::force_phase_intent(backend, AmsAction::UNLOADING);
    CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/true);
    CfsTestAccess::complete_action(backend);
    REQUIRE(backend.get_system_info().action == AmsAction::ERROR);
    REQUIRE(backend.current_error().has_value());
    lang.emplace("fr");
    CHECK(std::string(lv_tr(backend.get_system_info().operation_detail.c_str()))
              .rfind("Le filament est encore", 0) == 0);

    // Still blocked: the condition the fault names has not changed.
    backend.fire_status(toolhead_sensor_frame(true));
    REQUIRE(backend.current_error().has_value());

    // The user pulls the stub out and the switch reads empty: the fault named
    // exactly this condition, so the fault clears.
    backend.fire_status(toolhead_sensor_frame(false));
    CHECK_FALSE(backend.current_error().has_value());
    CHECK(backend.get_system_info().action == AmsAction::IDLE);
}

TEST_CASE("CFS phase verify: only the matching sensor edge retires a fault", "[ams][cfs][968]") {
    using V = AmsBackendCfs::PhaseVerdict;
    CHECK(AmsBackendCfs::phase_fault_resolved(V::UnloadLeftFilament, /*filament_detected=*/false));
    CHECK_FALSE(AmsBackendCfs::phase_fault_resolved(V::UnloadLeftFilament, true));
    CHECK(AmsBackendCfs::phase_fault_resolved(V::LoadDidNotReachNozzle, true));
    CHECK_FALSE(AmsBackendCfs::phase_fault_resolved(V::LoadDidNotReachNozzle, false));
    CHECK_FALSE(AmsBackendCfs::phase_fault_resolved(V::Ok, false));
    CHECK_FALSE(AmsBackendCfs::phase_fault_resolved(V::Unverifiable, true));
}

TEST_CASE("CFS box runout notice: a fresh mid-job runout with a fed toolhead",
          "[ams][cfs][runout]") {
    using B = AmsBackendCfs;
    CHECK(B::box_runout_needs_notice(0, 1, /*job_running=*/true, /*toolhead=*/true));

    // The latch reads 1 on an idle machine and on the first frame after
    // connect; neither is a runout that just happened.
    CHECK_FALSE(B::box_runout_needs_notice(-1, 1, true, true));
    CHECK_FALSE(B::box_runout_needs_notice(1, 1, true, true));
    // Reload, not runout.
    CHECK_FALSE(B::box_runout_needs_notice(1, 0, true, true));
    // No job: nothing is consuming the tube.
    CHECK_FALSE(B::box_runout_needs_notice(0, 1, false, true));
    // Toolhead already empty: the firmware's own runout fault covers it.
    CHECK_FALSE(B::box_runout_needs_notice(0, 1, true, false));
}

TEST_CASE("CFS box runout mid-job warns that the print continues on the tube",
          "[ams][cfs][runout][toast]") {
    helix::test::StartedBackend<CfsLifecycleHelper> backend;
    helix::test::ToastLog toasts;
    const auto frame = [](int useup) {
        json box = make_multi_unit_box(1);
        box["filament_useup"] = useup;
        return json{{"params", json::array({json{{"filament_switch_sensor filament_sensor",
                                                  {{"filament_detected", true}}},
                                                 {"box", box}},
                                            0})}};
    };
    helix::test::set_wire_state(backend.state, helix::PrintJobState::PRINTING);
    backend.fire_status(frame(0));
    backend.fire_status(frame(1));
    toasts.expect_one(
        ToastSeverity::WARNING,
        "The CFS ran out of filament. Printing continues on what is left in the tube.", 10000);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

// The weak give-up lines need the box's runout latch and a pause; `!!` lines
// stay with the key8xx classifier.
TEST_CASE("CFS runout: a give-up line counts only with the latch and a pause", "[ams][cfs][1250]") {
    struct Row {
        const char* line;
        int useup;
        bool paused;
        bool claimed;
    };
    const Row row = GENERATE(
        Row{"// material refill aborted", 1, true, true},
        Row{"// material refill aborted", 0, true, false},
        Row{"// material refill aborted", 1, false, false},
        Row{"// no identical supplies", 1, false, false},
        Row{"// disable material automatic refill", 1, false, false},
        Row{R"(!! {"code":"key840","values":[]})", 1, true, false},
        Row{"!! no identical supplies", 1, true, false},
        Row{"!! material refill aborted", 1, true, false}, Row{"ok", 1, true, false},
        Row{"// echo: busy", 1, true, false}, Row{"// Klipper state: Ready", 1, true, false},
        Row{"// probe at 10.000,10.000 is z=0.100", 1, true, false}, Row{"", 1, true, false});
    CAPTURE(row.line, row.useup, row.paused);

    helix::test::StartedBackend<CfsRemapHelper> backend;
    backend.fire_status(make_cfs_notification(make_runout_box(row.useup)));
    const auto ev =
        backend.classify_error(row.line, row.paused ? paused_ctx() : helix::ClassifyContext{});

    REQUIRE(ev.has_value() == row.claimed);
    if (ev) {
        CHECK(ev->detail == "material refill aborted");
        CHECK(ev->recovery_actions.size() == 2);
    }
}

// Endless spool capabilities
//
// CFS had no capability test at all, and its old answer was
// {supported=true, editable=false, description="Auto-refill enabled"|"disabled"} —
// so auto-refill on and off were indistinguishable to any UI, and the only place
// the real state lived was an untranslated English string.

TEST_CASE("CFS endless spool: auto-refill on and off are distinguishable",
          "[ams][cfs][endless_spool][1391]") {
    const char* paired = R"([["101001","01A1A1A",["T1B","T1C"],"PLA"],
                             ["101001","0FFFFFF",["T1A"],"PLA"]])";
    const char* singles = R"([["101001","0FFFFFF",["T1A"],"PLA"],
                              ["101001","01A1A1A",["T1B"],"PLA"],
                              ["101001","01A1A1A",["T1C"],"PLA"],
                              ["101001","01A1A1A",["T1D"],"PLA"]])";
    enum class Then { Nothing, StockDelta, FlatFrame };
    struct Row {
        const char* name;
        const char* same_material; // nullptr = key absent
        int auto_refill;
        Then then;
        EndlessSpoolEnabled enabled;
        bool reported;
    };
    const Row row = GENERATE_COPY(
        Row{"a two-lane group", paired, 1, Then::Nothing, EndlessSpoolEnabled::On, true},
        Row{"no pairing", singles, 1, Then::Nothing, EndlessSpoolEnabled::OnWithoutBackup, true},
        Row{"no data is not a negative", nullptr, 1, Then::Nothing, EndlessSpoolEnabled::On, false},
        Row{"switched off", nullptr, 0, Then::Nothing, EndlessSpoolEnabled::Off, false},
        Row{"a stock delta keeps the grouping", singles, 1, Then::StockDelta,
            EndlessSpoolEnabled::OnWithoutBackup, true},
        Row{"a flat frame drops it", singles, 1, Then::FlatFrame, EndlessSpoolEnabled::On, false});
    INFO(row.name);

    helix::test::StartedBackend<CfsRemapHelper> backend;
    json box = make_runout_box(0);
    box["auto_refill"] = row.auto_refill;
    if (row.same_material) {
        box["same_material"] = json::parse(row.same_material, nullptr, false);
    }
    backend.fire_status(make_cfs_notification(box));
    if (row.then == Then::StockDelta) {
        json delta = make_runout_box(0);
        delta["T1"]["remain_len"] = std::vector<std::string>{"40", "0", "46", "50"};
        backend.fire_status(make_cfs_notification(delta));
    } else if (row.then == Then::FlatFrame) {
        // With no runout chain the flat frame carries no backup edge of its own.
        json flat = make_flat_fork_box();
        flat["runout"] = nullptr;
        backend.fire_status(make_cfs_notification(flat));
    }

    const auto caps = backend.get_endless_spool_capabilities();
    CHECK(caps.availability == EndlessSpoolAvailability::Available);
    CHECK(caps.enabled == row.enabled);
    CHECK(caps.editability == EndlessSpoolEditability::ReadOnly);
    CHECK(caps.restriction == EndlessSpoolRestriction::FirmwareManaged);

    const auto info = backend.get_system_info();
    CHECK(info.endless_spool_groups_reported == row.reported);
    REQUIRE(info.endless_spool_group_ids.size() == (row.reported ? 16u : 0u));
    if (row.same_material == paired) {
        for (int i = 0; i < 16; ++i) {
            // T1B and T1C share group 0, T1A is alone, the rest are ungrouped.
            CHECK(info.endless_spool_group_ids[i] == (i == 0 ? 1 : i == 1 || i == 2 ? 0 : -1));
        }
    }

    // The firmware manages it: no per-slot relation to draw and no writes.
    CHECK(backend.get_endless_spool_config().empty());
    CHECK(endless_spool_backup_for(backend.get_endless_spool_config(), 0) == -1);
    const auto result = backend.set_endless_spool_backup(0, 1);
    CHECK(result.result == AmsResult::NOT_SUPPORTED);
    CHECK(result.user_msg ==
          endless_spool_restriction_text(EndlessSpoolRestriction::FirmwareManaged));
    CHECK_FALSE(backend.reset_endless_spool().success());
}

TEST_CASE("CFS a grade the box has no code for is never written as its base polymer",
          "[ams][cfs][firmware_writeback][endless_spool]") {
    struct Row {
        const char* material;
        const char* code;
        bool written; // a recycled grade goes out as its polymer
    };
    const Row row =
        GENERATE(Row{"RePETG", "000003", true}, Row{"repetg", "000003", true},
                 Row{"Recycled PETG", "000003", true}, Row{"Silk PLA", "000001", false},
                 Row{"PLA+", "000001", false}, Row{"PLA Copper", "000001", false},
                 Row{"PETG-CF15", "000003", false}, Row{"PETG Carbon Fiber", "000003", false},
                 Row{"RePETG-CF", "000003", false});
    INFO(row.material);

    helix::test::RegisteredWired<CfsRemapHelper> reg;
    auto& b = *reg;
    b.fire_status(make_cfs_notification(
        make_single_unit_box({"-1", "-1", "-1", "-1"}, {"-1", "-1", "-1", "-1"})));
    b.captured.clear();
    SlotInfo edit = b.get_slot_info(0);
    edit.material = row.material;
    edit.brand = "ACME";
    edit.color_rgb = 0x333536;
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
    REQUIRE_FALSE(b.captured.empty());

    const std::string write = std::string("PART=material_type DATA=") + row.code;
    CHECK((b.captured[0].find(write) != std::string::npos) == row.written);
}

TEST_CASE("CFS says when the box holds no material for a lane that names one",
          "[ams][cfs][firmware_writeback][endless_spool]") {
    helix::test::RegisteredWired<CfsRemapHelper> reg;
    auto& b = *reg;
    const json unlabeled =
        make_single_unit_box({"-1", "-1", "-1", "-1"}, {"0333536", "0333536", "-1", "-1"});
    b.fire_status(make_cfs_notification(unlabeled));

    auto label = [&](int slot, const char* material) {
        SlotInfo edit = b.get_slot_info(slot);
        edit.material = material;
        edit.brand = "ACME";
        edit.color_rgb = 0x333536;
        REQUIRE(b.commit_user_edit(slot, b.get_slot_info(slot), edit).success());
        const auto record = CfsTestAccess::get_override(b, slot);
        REQUIRE(record.has_value());
        helix::test::file_override_as_lane_records(b, slot, *record);
    };
    label(0, "Unobtanium");
    label(1, "RePETG");
    // The box restates only the colours: no code went out for Unobtanium, and
    // this frame has not yet caught up with RePETG's.
    b.fire_status(make_cfs_notification(unlabeled));
    CHECK(b.firmware_lacks_slot_material(0));
    // A lane whose material has a code is not one the box lacks for good.
    CHECK_FALSE(b.firmware_lacks_slot_material(1));
    // A lane naming nothing lacks nothing.
    CHECK_FALSE(b.firmware_lacks_slot_material(2));

    // The printer's own screen labels the bay.
    b.fire_status(make_cfs_notification(
        make_single_unit_box({"000003", "-1", "-1", "-1"}, {"0333536", "0333536", "-1", "-1"})));
    CHECK_FALSE(b.firmware_lacks_slot_material(0));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "CFS a brand assigned to a bay stands before and after the next box poll",
                 "[ams][cfs][firmware_writeback][brand_after_clear]") {
    // The bay read Creality: cleared of its code, or coded. The next poll repeats
    // the cleared box, or echoes the codes written.
    const bool coded = GENERATE(false, true);
    CAPTURE(coded);

    CfsOverrideRig rig("cfs_brand_assigned");
    CfsTestAccess::mark_running(*rig.backend);
    const char* code = coded ? "101001" : "-1";
    const char* color = coded ? "0FFFFFF" : "-1";
    const json before =
        make_unit_box_explicit({code, code, "-1", "-1"}, {color, color, "-1", "-1"},
                               {"unknown", "unknown", "none", "none"}, {"100", "100", "-1", "-1"});
    rig.poll(before);
    rig.backend->refresh_lane_records();
    helix::ui::UpdateQueue::instance().drain();

    struct Spool {
        int id;
        const char* brand;
        const char* material;
        const char* name;
        uint32_t color;
    };
    const Spool spools[] = {{9, "Filament PM", "RePETG", "Proof (Recycled)", 0x333536},
                            {10, "Polymaker", "PLA", "Jet Black", 0x1A1A2E}};
    for (int slot = 0; slot < 2; ++slot) {
        REQUIRE(rig.backend->get_slot_info(slot).brand == "Creality");
        SlotInfo edit = rig.backend->get_slot_info(slot);
        edit.spoolman_id = spools[slot].id;
        edit.brand = spools[slot].brand;
        edit.material = spools[slot].material;
        edit.spool_name = spools[slot].name;
        edit.color_rgb = spools[slot].color;
        REQUIRE(
            rig.backend->commit_user_edit(slot, rig.backend->get_slot_info(slot), edit).success());
    }
    rig.backend->refresh_lane_records();
    helix::ui::UpdateQueue::instance().drain();

    auto check = [&] {
        for (int slot = 0; slot < 2; ++slot) {
            const SlotInfo now = rig.backend->get_slot_info(slot);
            CHECK(now.brand == spools[slot].brand);
            CHECK(now.material == spools[slot].material);
            CHECK(now.spool_name == spools[slot].name);
        }
    };
    check();
    rig.poll(coded ? make_unit_box_explicit(
                         {"000003", "000001", "-1", "-1"}, {"0333536", "01A1A2E", "-1", "-1"},
                         {"unknown", "unknown", "none", "none"}, {"100", "100", "-1", "-1"})
                   : before);
    check();
}

// box.py keeps printing when a slot runs dry and says so only on the console,
// as an echo, which no error classifier reads. Wording from a K2 Plus bundle.
TEST_CASE("CFS runout: box.py carrying on from the tube warns, naming the slot",
          "[ams][cfs][runout_continue]") {
    CfsRemapHelper backend;
    helix::test::ToastLog toasts;
    helix::ClassifyContext printing;
    printing.is_printing = true;
    const std::string line = "// [BOX]: Box 1, slot 2 ran out. The print carries on with the "
                             "filament left in the tube.";

    SECTION("mid-print: a warning toast naming the slot, and the line stays unclaimed") {
        CHECK_FALSE(backend.classify_error(line, printing).has_value());
        toasts.expect_one(ToastSeverity::WARNING,
                          "The CFS ran out of filament in Slot 2. Printing continues on what is "
                          "left in the tube.",
                          10000);
    }

    SECTION("a slot in the second box is named by its place in the chain") {
        (void)backend.classify_error("// [BOX]: Box 2, slot 1 ran out. The print carries on with "
                                     "the filament left in the tube.",
                                     printing);
        toasts.expect_one(ToastSeverity::WARNING,
                          "The CFS ran out of filament in Slot 5. Printing continues on what is "
                          "left in the tube.",
                          10000);
    }

    SECTION("a line that names no slot still warns") {
        (void)backend.classify_error(
            "// [BOX]: Ran out. The print carries on with the filament left in the tube.",
            printing);
        toasts.expect_one(
            ToastSeverity::WARNING,
            "The CFS ran out of filament. Printing continues on what is left in the tube.", 10000);
    }

    SECTION("outside a running print nothing is shown") {
        (void)backend.classify_error(line, helix::ClassifyContext{});
        helix::ClassifyContext paused = printing;
        paused.is_paused = true;
        (void)backend.classify_error(line, paused);
        CHECK(toasts.shown.empty());
    }

    SECTION("the box's other progress lines show nothing") {
        (void)backend.classify_error("// [BOX]: Priming 20.0mm (resume)", printing);
        (void)backend.classify_error("// [BOX]: Box 1, slot 2 leftover filament did not run out "
                                     "within 3 m; treating the loaded filament as the external "
                                     "spool",
                                     printing);
        CHECK(toasts.shown.empty());
    }
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

// The bundle's job: box.py repeated the runout line five times in eight minutes
// for one slot, the user reloaded the slot (box.py echoes "Loading Box 1, slot 2"),
// and the slot ran out again. One warning per runout.
TEST_CASE("CFS runout: box.py's repeated carry-on lines warn once a runout",
          "[ams][cfs][runout_continue]") {
    helix::test::StartedBackend<CfsLifecycleHelper> backend;
    helix::test::set_wire_state(backend.state, helix::PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    helix::test::ScopedNoticeCapture notices;
    helix::ClassifyContext printing;
    printing.is_printing = true;
    const std::string ran_out = "// [BOX]: Box 1, slot 2 ran out. The print carries on with the "
                                "filament left in the tube.";
    const std::string warning = "The CFS ran out of filament in Slot 2. Printing continues on "
                                "what is left in the tube.";
    for (int i = 0; i < 5; ++i) {
        (void)backend.classify_error(ran_out, printing);
    }
    CHECK(notices.count(warning) == 1);

    SECTION("another slot running out still warns") {
        (void)backend.classify_error("// [BOX]: Box 1, slot 1 ran out. The print carries on with "
                                     "the filament left in the tube.",
                                     printing);
        CHECK(notices.all().size() == 2);
    }

    SECTION("box.py loading the slot again re-arms it") {
        (void)backend.classify_error("// [BOX]: Loading Box 1, slot 2", printing);
        (void)backend.classify_error(ran_out, printing);
        CHECK(notices.count(warning) == 2);
    }

    SECTION("loading a different slot leaves this one warned") {
        (void)backend.classify_error("// [BOX]: Loading Box 1, slot 1", printing);
        (void)backend.classify_error(ran_out, printing);
        CHECK(notices.count(warning) == 1);
    }

    SECTION("the next job warns afresh") {
        helix::test::set_wire_state(backend.state, helix::PrintJobState::COMPLETE);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        helix::test::set_wire_state(backend.state, helix::PrintJobState::PRINTING);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        (void)backend.classify_error(ran_out, printing);
        CHECK(notices.count(warning) == 2);
    }
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

namespace {

// box.py's status while it prints Box 1 slot 1 on: during a runout its clog
// detector stands down (state "disabled", no extruder delta) and runout.leftover_mm
// counts the tube down. When the runout clears with the slot still feeding, the
// detector is "active" again and leftover_mm is null.
json fork_runout_frame(bool runout_open, bool detector_enabled = true,
                       bool leftover_counted = true) {
    json box = make_flat_fork_box();
    box["load_path"] =
        json{{"source_slot", 0},
             {"box_addr", 1},
             {"tracking_active", true},
             {"clog_detection", json{{"enabled", detector_enabled},
                                     {"state", !detector_enabled ? "disabled"
                                               : runout_open     ? "disabled"
                                                                 : "active"},
                                     {"baseline_ready", !runout_open},
                                     {"extruder_delta_mm", runout_open ? json(nullptr) : json(0.0)},
                                     {"extruder_threshold_mm", 80.0},
                                     {"triggered", false}}}};
    box["runout"] =
        json{{"loaded_slot", 0},
             {"chain", json::array({1})},
             {"leftover_mm", runout_open && leftover_counted ? json(640) : json(nullptr)}};
    return box;
}

} // namespace

// A faulty inlet sensor flaps a slot RUNOUT -> OK -> RUNOUT while the spool is
// fine. box.py ends that runout once the tube should have run dry and the hub
// still shows the slot loaded: the slot keeps feeding and the clog detector
// counts again. The warning ends with it.
TEST_CASE("CFS runout: a runout that clears with the slot still feeding ends its warning",
          "[ams][cfs][runout_continue]") {
    helix::test::StartedBackend<CfsLifecycleHelper> backend;
    helix::test::set_wire_state(backend.state, helix::PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    helix::test::ScopedNoticeCapture notices;
    helix::ClassifyContext printing;
    printing.is_printing = true;
    const std::string ran_out = "// [BOX]: Box 1, slot 1 ran out. The print carries on with the "
                                "filament left in the tube.";
    const std::string warning = "The CFS ran out of filament in Slot 1. Printing continues on "
                                "what is left in the tube.";
    const std::string cleared = "The CFS runout on Slot 1 cleared. Printing continues normally.";

    backend.fire_status(make_cfs_notification(fork_runout_frame(false)));

    SECTION("a flapping sensor inside one runout warns once and never says it cleared") {
        backend.fire_status(make_cfs_notification(fork_runout_frame(true)));
        for (int i = 0; i < 3; ++i) {
            (void)backend.classify_error(ran_out, printing);
            backend.fire_status(make_cfs_notification(fork_runout_frame(true)));
        }
        CHECK(notices.count(warning) == 1);
        CHECK(notices.count(cleared) == 0);
    }

    SECTION("the runout clearing says so once, and a later runout warns again") {
        backend.fire_status(make_cfs_notification(fork_runout_frame(true)));
        (void)backend.classify_error(ran_out, printing);
        backend.fire_status(make_cfs_notification(fork_runout_frame(false)));
        backend.fire_status(make_cfs_notification(fork_runout_frame(false)));
        REQUIRE(notices.count(cleared) == 1);
        CHECK(notices.all().back().keep_in_history);

        backend.fire_status(make_cfs_notification(fork_runout_frame(true)));
        (void)backend.classify_error(ran_out, printing);
        CHECK(notices.count(warning) == 2);
    }

    SECTION("a runout that ends with the box no longer feeding the slot says nothing") {
        backend.fire_status(make_cfs_notification(fork_runout_frame(true)));
        (void)backend.classify_error(ran_out, printing);
        json released = fork_runout_frame(false);
        released["load_path"]["tracking_active"] = false;
        released["load_path"]["clog_detection"]["state"] = "inactive";
        backend.fire_status(make_cfs_notification(released));
        CHECK(notices.count(cleared) == 0);
    }

    SECTION("a warning that arrives before the status shows the runout stands") {
        (void)backend.classify_error(ran_out, printing);
        backend.fire_status(make_cfs_notification(fork_runout_frame(false)));
        (void)backend.classify_error(ran_out, printing);
        CHECK(notices.count(cleared) == 0);
        CHECK(notices.count(warning) == 1);
    }

    SECTION("a runout the screen never warned about clears silently") {
        backend.fire_status(make_cfs_notification(fork_runout_frame(true)));
        backend.fire_status(make_cfs_notification(fork_runout_frame(false)));
        CHECK(notices.count(cleared) == 0);
    }
    helix::ui::UpdateQueue::instance().drain_until_empty();
}
