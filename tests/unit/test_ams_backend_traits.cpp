// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_backend_traits.cpp
 * @brief Each AmsBackendMock persona answers the constant capability questions
 *        exactly as the real backend it stands in for.
 *
 * The mock is what every `--test` run drives. Its personas take their traits
 * from the real backends' kTraits, so a capability a real backend changes
 * reaches the mock with no second edit. These cases fail the moment the two
 * disagree on any field.
 */

#include "ams_backend_ace.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_indx.h"
#include "ams_backend_lane_status.h"
#include "ams_backend_mock.h"
#include "ams_backend_multiace.h"
#include "ams_backend_openams.h"
#include "ams_backend_qidi.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/qidi_box_test_access.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// The mock's traits with the fields it answers from itself copied from @p real,
/// so the comparison covers every other field. Environment data is faked for
/// every persona (HELIX_MOCK_AMS_ENV); consumption tracking is a test hook.
BackendTraits comparable(const AmsBackendMock& mock, const BackendTraits& real) {
    BackendTraits t = mock.traits();
    t.has_environment_sensors = real.has_environment_sensors;
    t.tracks_consumption_natively = real.tracks_consumption_natively;
    return t;
}

template <class Real> void check_persona(void (AmsBackendMock::*set_persona)(bool)) {
    AmsBackendMock mock(4);
    if (set_persona) {
        (mock.*set_persona)(true);
    }
    CHECK(comparable(mock, Real::kTraits) == Real::kTraits);
}

} // namespace

TEST_CASE("Mock personas answer their real backend's traits",
          "[ams][mock][traits][tool_switcher][1784]") {
    SECTION("Happy Hare (default persona)") {
        check_persona<AmsBackendHappyHare>(nullptr);
    }
    SECTION("AFC") {
        check_persona<AmsBackendAfc>(&AmsBackendMock::set_afc_mode);
    }
    SECTION("Tool changer") {
        check_persona<AmsBackendToolChanger>(&AmsBackendMock::set_tool_changer_mode);
    }
    SECTION("AD5X IFS") {
        check_persona<AmsBackendAd5xIfs>(&AmsBackendMock::set_ifs_mode);
    }
    SECTION("Snapmaker U1") {
        check_persona<AmsBackendSnapmaker>(&AmsBackendMock::set_snapmaker_mode);
    }
}

TEST_CASE("Mock environment sensors follow the configured environment mode",
          "[ams][mock][traits]") {
    AmsBackendMock mock(4);
    mock.set_environment_mode("passive");
    CHECK(mock.has_environment_sensors());
    mock.set_environment_mode("none");
    CHECK_FALSE(mock.has_environment_sensors());
}

TEST_CASE("A backend that sets no traits answers the base defaults", "[ams][traits]") {
    const BackendTraits t{};
    CHECK(t.has_physical_tray);
    CHECK(t.slot_status_tracks_filament);
    CHECK(t.allows_implicit_chaining);
    CHECK_FALSE(t.supports_auto_heat_on_load);
    CHECK_FALSE(t.supports_auto_heat_on_unload);
    CHECK_FALSE(t.holds_optimistic_action);
    CHECK_FALSE(t.unloads_stand_alone);
    CHECK_FALSE(t.has_per_slot_loaded_authority);
}

TEST_CASE("Real kTraits keep the answers the UI branches on", "[ams][traits]") {
    // The persona cases above compare the mock with these structs, so they
    // cannot catch a wrong value here. These pin the ones a lane-per-tool
    // system must keep.
    CHECK(AmsBackendHappyHare::kTraits.has_physical_tray);
    CHECK_FALSE(AmsBackendHappyHare::kTraits.recovers_filament_on_resume);
    CHECK_FALSE(AmsBackendHappyHare::kTraits.should_suppress_idle_runout_modal);
    CHECK(AmsBackendHappyHare::kTraits.supports_reset);
    CHECK_FALSE(AmsBackendHappyHare::kTraits.allows_implicit_chaining);
    CHECK_FALSE(AmsBackendSnapmaker::kTraits.has_physical_tray);
    // Reset is offered only where it clears something the backend keeps.
    CHECK_FALSE(AmsBackendSnapmaker::kTraits.supports_reset);
    CHECK_FALSE(AmsBackendToolChanger::kTraits.supports_reset);
    CHECK_FALSE(AmsBackendQidi::kTraits.supports_reset);
    CHECK_FALSE(AmsBackendLaneStatus::kTraits.supports_reset);
    // Only a backend silent until its firmware starts holds the UI's action.
    CHECK(AmsBackendHappyHare::kTraits.holds_optimistic_action);
    CHECK_FALSE(AmsBackendAfc::kTraits.holds_optimistic_action);
    CHECK(AmsBackendSnapmaker::kTraits.holds_optimistic_action);
    // A tool changer's dock is the first half of a swap; a U1 unload is whole.
    CHECK(AmsBackendSnapmaker::kTraits.unloads_stand_alone);
    CHECK_FALSE(AmsBackendToolChanger::kTraits.unloads_stand_alone);
    CHECK_FALSE(AmsBackendHappyHare::kTraits.unloads_stand_alone);
    CHECK_FALSE(AmsBackendAfc::kTraits.unloads_stand_alone);
    // A tool changer's spools hang outside the machine: no case to draw.
    CHECK_FALSE(AmsBackendToolChanger::kTraits.has_physical_tray);
    // Console-equipped firmwares send one command per user action.
    CHECK_FALSE(AmsBackendAfc::kTraits.allows_implicit_chaining);
    // Backends whose firmware names the seated lane per slot; Happy Hare and the
    // tool changer keep the aggregate (current_slot, filament_loaded) rule.
    CHECK(AmsBackendQidi::kTraits.has_per_slot_loaded_authority);
    CHECK(helix::printer::AmsBackendCfs::kTraits.has_per_slot_loaded_authority);
    CHECK(AmsBackendAce::kTraits.has_per_slot_loaded_authority);
    CHECK(AmsBackendAd5xIfs::kTraits.has_per_slot_loaded_authority);
    CHECK_FALSE(AmsBackendHappyHare::kTraits.has_per_slot_loaded_authority);
    // Firmware that reports a spool id per lane.
    CHECK(AmsBackendAfc::kTraits.printer_reports_spool_ids);
    CHECK(AmsBackendHappyHare::kTraits.printer_reports_spool_ids);
    CHECK_FALSE(BackendTraits{}.printer_reports_spool_ids);
}

TEST_CASE("Real kTraits name each machine's positions and constant answers", "[ams][traits]") {
    using helix::ui::LaneNoun;
    CHECK(BackendTraits{}.lane_noun == LaneNoun::Slot);
    CHECK(BackendTraits{}.tool_noun == LaneNoun::Tool);
    CHECK(BackendTraits{}.toolhead_style_hint == ToolheadStyle::AUTO);
    CHECK(AmsBackendHappyHare::kTraits.lane_noun == LaneNoun::Gate);
    CHECK(AmsBackendAfc::kTraits.lane_noun == LaneNoun::Lane);
    CHECK(AmsBackendToolChanger::kTraits.lane_noun == LaneNoun::Tool);
    CHECK(AmsBackendSnapmaker::kTraits.lane_noun == LaneNoun::Feeder);
    CHECK(AmsBackendSnapmaker::kTraits.tool_noun == LaneNoun::Toolhead);
    CHECK(AmsBackendMultiAce(nullptr, nullptr).lane_noun() == LaneNoun::Feeder);
    CHECK(AmsBackendMultiAce(nullptr, nullptr).tool_noun() == LaneNoun::Toolhead);
    CHECK(helix::printer::AmsBackendCfs::kTraits.toolhead_style_hint == ToolheadStyle::CREALITY_K2);
    CHECK(AmsBackendAfc::kTraits.sets_active_spool_on_link);
    CHECK_FALSE(AmsBackendHappyHare::kTraits.sets_active_spool_on_link);
    CHECK(AmsBackendSnapmaker::kTraits.print_routing_resets_to_identity);
    CHECK(AmsBackendIndx::kIndxTraits.heads_share_heater);
    CHECK_FALSE(AmsBackendToolChanger::kTraits.heads_share_heater);
    CHECK(AmsBackendToolChanger::kTraitsWithFeed.carriage_can_be_empty);
    CHECK(AmsBackendIndx::kIndxTraits.carriage_can_be_empty);
    CHECK(AmsBackendMultiAce(nullptr, nullptr).carriage_can_be_empty());
    CHECK_FALSE(AmsBackendHappyHare::kTraits.carriage_can_be_empty);
}

TEST_CASE("A U1 owns a spool per tool and has no bypass", "[ams][traits][spoolman]") {
    // The Spoolman active-spool sync assigns per tool only where this holds.
    AmsBackendSnapmaker u1(nullptr, nullptr);
    CHECK(u1.supports_per_tool_spool_assignment());
    CHECK_FALSE(u1.is_bypass_active());
}

TEST_CASE("Each optional interface answers only on the backends that implement it",
          "[ams][traits][cfs][happy_hare][afc][toolchanger]") {
    helix::printer::AmsBackendCfs cfs(nullptr, nullptr);
    AmsBackendAce ace(nullptr, nullptr);
    AmsBackendAd5xIfs ad5x(nullptr, nullptr);
    AmsBackendAfc afc(nullptr, nullptr);
    AmsBackendHappyHare happy_hare(nullptr, nullptr);
    AmsBackendIndx indx(nullptr, nullptr);
    AmsBackendMultiAce multi_ace(nullptr, nullptr);
    AmsBackendOpenAms openams(nullptr, nullptr);
    AmsBackendQidi qidi(nullptr, nullptr);
    AmsBackendSnapmaker snapmaker(nullptr, nullptr);
    AmsBackendToolChanger tool_changer(nullptr, nullptr);
    AmsBackendMock mock(4);

    struct Row {
        const AmsBackend* backend;
        const ICfsCalibration* calibration = nullptr;
        const IGateSelector* gates = nullptr;
        const ILaneRecovery* recovery = nullptr;
        const INarrationMatcher* narration = nullptr;
        const IFeederControl* feeder = nullptr;
        const IStepOperation* steps = nullptr;
        const IInsertSignals* insert = nullptr;
        const IDryer* dryer = nullptr;
        const IPrintRouting* routing = nullptr;
        const ISpoolRetention* retention = nullptr;
        const IClogDetectionConfig* clog = nullptr;
        const IFirmwarePromptDedup* prompt_dedup = nullptr;
        const ISharedSpoolLanes* shared_spools = nullptr;
        const ILaneFaults* lane_faults = nullptr;
        const IRunoutOtherHead* runout_other_head = nullptr;
        const IPrintAreaIntrusion* print_area = nullptr;
        const ISpoolmanTagLinks* tag_links = nullptr;
        const IEditFollowUp* edit_follow_up = nullptr;
        const IToolPark* park = nullptr;
    };
    const Row rows[] = {
        {.backend = &ace, .dryer = &ace},
        {.backend = &ad5x, .steps = &ad5x, .insert = &ad5x, .routing = &ad5x},
        {.backend = &multi_ace,
         .steps = &multi_ace,
         .insert = &multi_ace,
         .dryer = &multi_ace,
         .routing = &multi_ace,
         .shared_spools = &multi_ace,
         .runout_other_head = &multi_ace,
         .park = &multi_ace},
        {.backend = &openams, .dryer = &openams},
        {.backend = &qidi, .dryer = &qidi},
        {.backend = &snapmaker,
         .steps = &snapmaker,
         .insert = &snapmaker,
         .routing = &snapmaker,
         .runout_other_head = &snapmaker,
         .park = &snapmaker},
        {.backend = &indx, .feeder = &indx, .steps = &indx, .edit_follow_up = &indx, .park = &indx},
        {.backend = &tool_changer,
         .feeder = &tool_changer,
         .steps = &tool_changer,
         .park = &tool_changer},
        {.backend = &afc,
         .recovery = &afc,
         .narration = &afc,
         .dryer = &afc,
         .retention = &afc,
         .lane_faults = &afc,
         .park = &afc},
        {.backend = &cfs,
         .calibration = &cfs,
         .routing = &cfs,
         .print_area = &cfs,
         .tag_links = &cfs},
        {.backend = &happy_hare,
         .gates = &happy_hare,
         .dryer = &happy_hare,
         .clog = &happy_hare,
         .prompt_dedup = &happy_hare},
        {.backend = &mock, .gates = &mock, .dryer = &mock, .routing = &mock, .park = &mock},
    };
    struct NothingImplementsThis {};
    for (const Row& row : rows) {
        INFO(ams_type_to_string(row.backend->get_type()));
        CHECK(row.backend->as<ICfsCalibration>() == row.calibration);
        CHECK(row.backend->as<IGateSelector>() == row.gates);
        CHECK(row.backend->as<ILaneRecovery>() == row.recovery);
        CHECK(row.backend->as<INarrationMatcher>() == row.narration);
        CHECK(row.backend->as<IFeederControl>() == row.feeder);
        CHECK(row.backend->as<IStepOperation>() == row.steps);
        CHECK(row.backend->as<IInsertSignals>() == row.insert);
        CHECK(row.backend->as<IDryer>() == row.dryer);
        CHECK(row.backend->as<IPrintRouting>() == row.routing);
        CHECK(row.backend->as<ISpoolRetention>() == row.retention);
        CHECK(row.backend->as<IClogDetectionConfig>() == row.clog);
        CHECK(row.backend->as<IFirmwarePromptDedup>() == row.prompt_dedup);
        CHECK(row.backend->as<ISharedSpoolLanes>() == row.shared_spools);
        CHECK(row.backend->as<ILaneFaults>() == row.lane_faults);
        CHECK(row.backend->as<IRunoutOtherHead>() == row.runout_other_head);
        CHECK(row.backend->as<IPrintAreaIntrusion>() == row.print_area);
        CHECK(row.backend->as<ISpoolmanTagLinks>() == row.tag_links);
        CHECK(row.backend->as<IEditFollowUp>() == row.edit_follow_up);
        CHECK(row.backend->as<IToolPark>() == row.park);
        // A start that promises a pre-print step needs something to build it.
        CHECK((!row.backend->requires_preprint_send() || row.routing != nullptr));
        CHECK(row.backend->as<NothingImplementsThis>() == nullptr);
    }
    // No capability and no narration template: the sidebar's coarse fallback.
    CHECK(operation_step_model(mock, StepOperationType::LOAD_SWAP).steps.empty());
    CHECK(operation_step_index_subject(mock, StepOperationType::LOAD_SWAP) == nullptr);
    CHECK_FALSE(dryer_info(afc, 0).supported);
}

TEST_CASE("A backend with no dryer interface reports no dryer", "[ams][traits][dryer][2044]") {
    // No units either: the question is asked for a unit index that does not exist.
    AmsBackendToolChanger tool_changer(nullptr, nullptr);
    AmsBackendAd5xIfs ad5x(nullptr, nullptr);
    const AmsBackend* const backends[] = {&tool_changer, &ad5x};
    for (const AmsBackend* backend : backends) {
        REQUIRE(backend->as<IDryer>() == nullptr);
        const DryerInfo dryer = dryer_info(*backend, 3);
        CHECK_FALSE(dryer.supported);
        CHECK_FALSE(dryer.active);
    }
}

TEST_CASE("Mock AFC load leaves only the new lane loaded", "[ams][mock][traits]") {
    AmsBackendMock mock(4);
    mock.set_afc_mode(true);
    mock.set_operation_delay(0);
    REQUIRE(mock.start());
    REQUIRE(mock.has_per_slot_loaded_authority());

    const int prior = mock.get_current_slot();
    REQUIRE(prior >= 0);
    REQUIRE(mock.slot_is_actively_loaded(prior));

    int target = -1;
    for (int i = 0; i < mock.get_system_info().total_slots; ++i) {
        if (i != prior && mock.get_slot_info(i).status == SlotStatus::AVAILABLE) {
            target = i;
            break;
        }
    }
    REQUIRE(target >= 0);

    REQUIRE(mock.load_filament(target).success());
    mock.wait_for_operation_thread();

    CHECK(mock.slot_is_actively_loaded(target));
    CHECK_FALSE(mock.slot_is_actively_loaded(prior));
    mock.stop();
}

// Runout ownership

namespace {

helix::ClassifyContext paused_job() {
    helix::ClassifyContext ctx;
    ctx.is_paused = true;
    ctx.is_printing = true;
    return ctx;
}

} // namespace

TEST_CASE("only CFS firmware owns a lane's identity", "[ams][traits][box_wins]") {
    CHECK(helix::printer::AmsBackendCfs::kTraits.firmware_owns_lane_identity);
    CHECK_FALSE(AmsBackendHappyHare::kTraits.firmware_owns_lane_identity);
    CHECK_FALSE(AmsBackendAfc::kTraits.firmware_owns_lane_identity);
    CHECK_FALSE(AmsBackendAd5xIfs::kTraits.firmware_owns_lane_identity);
    CHECK_FALSE(AmsBackendAce::kTraits.firmware_owns_lane_identity);
    CHECK_FALSE(AmsBackendQidi::kTraits.firmware_owns_lane_identity);
    CHECK_FALSE(AmsBackendOpenAms::kTraits.firmware_owns_lane_identity);
    CHECK_FALSE(AmsBackendToolChanger::kTraits.firmware_owns_lane_identity);
    CHECK_FALSE(AmsBackendSnapmaker::kTraits.firmware_owns_lane_identity);
}

TEST_CASE("runout ownership traits match the table", "[ams][traits][runout_traits]") {
    struct Row {
        const char* name;
        BackendTraits traits;
        bool raises_runout_fault;
        bool raises_runout_fault_during_job;
        bool parks_off_toolhead_when_idle;
    };
    const Row rows[] = {
        {"Happy Hare", AmsBackendHappyHare::kTraits, true, true, false},
        {"AFC", AmsBackendAfc::kTraits, true, true, false},
        {"AD5X IFS", AmsBackendAd5xIfs::kTraits, true, false, true},
        {"CFS", helix::printer::AmsBackendCfs::kTraits, true, true, true},
        {"ACE", AmsBackendAce::kTraits, false, false, false},
        {"QIDI Box", AmsBackendQidi::kTraits, false, false, false},
        {"OpenAMS", AmsBackendOpenAms::kTraits, false, false, false},
        {"Tool changer", AmsBackendToolChanger::kTraits, false, false, false},
        {"Snapmaker", AmsBackendSnapmaker::kTraits, false, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(row.traits.raises_runout_fault == row.raises_runout_fault);
        CHECK(row.traits.raises_runout_fault_during_job == row.raises_runout_fault_during_job);
        CHECK(row.traits.parks_filament_off_toolhead_when_idle == row.parks_off_toolhead_when_idle);
    }
}

// The backends that raise a runout fault pin that trait beside the runout fixture that proves
// they raise it (the [runout_traits] cases in their own test files). These are the other side:
// a backend with no runout fault of its own must produce no error event for a runout, or the
// generic modal would be silenced with nothing put in its place.
TEST_CASE("runout_fault_traits_match_the_error_hooks", "[ams][traits][runout_traits]") {
    const std::string runout_line = "!! Filament runout";

    SECTION("ACE has no error hook") {
        AmsBackendAce backend(nullptr, nullptr);
        CHECK_FALSE(backend.classify_error(runout_line, paused_job()).has_value());
        CHECK_FALSE(backend.current_error().has_value());
    }

    SECTION("OpenAMS raises faults of the manager, not a runout") {
        AmsBackendOpenAms backend(nullptr, nullptr);
        CHECK_FALSE(backend.classify_error(runout_line, paused_job()).has_value());
        CHECK_FALSE(backend.current_error().has_value());
    }

    SECTION("Snapmaker classifies only the missing-filament-type refusal") {
        AmsBackendSnapmaker backend(nullptr, nullptr);
        CHECK_FALSE(backend.classify_error(runout_line, paused_job()).has_value());
        CHECK_FALSE(backend.current_error().has_value());
    }

    SECTION("a tool changer raises dock-sensor faults, not a runout") {
        AmsBackendToolChanger backend(nullptr, nullptr);
        CHECK_FALSE(backend.classify_error(runout_line, paused_job()).has_value());
        CHECK_FALSE(backend.current_error().has_value());
    }

    SECTION("QIDI Box reports a blocked slot with a dismiss-only dialog") {
        helix::test::StartedBackend<AmsBackendQidi> backend;
        CHECK_FALSE(backend.classify_error(runout_line, paused_job()).has_value());
        CHECK_FALSE(backend.current_error().has_value());
        fire_vars(backend,
                  json{{"enable_box", 1}, {"slot0", 1}, {"slot1", -3}, {"slot2", 1}, {"slot3", 1}});
        auto ev = backend.current_error();
        REQUIRE(ev.has_value());
        // Nothing to resume or reload from: the generic runout modal is the surface
        // that offers the user a way forward.
        REQUIRE(ev->recovery_actions.size() == 1);
        CHECK(ev->recovery_actions[0].gcode.empty());
    }
}

TEST_CASE("Keep Spool Info on Eject applies where the lane record is the only identity",
          "[ams][capabilities][keep_spool]") {
    CHECK(helix::AmsBackendToolChanger(nullptr, nullptr).lane_record_is_only_identity());
    // Firmware that holds the spool decides an eject itself.
    CHECK_FALSE(helix::AmsBackendAfc(nullptr, nullptr).lane_record_is_only_identity());
    CHECK_FALSE(helix::AmsBackendHappyHare(nullptr, nullptr).lane_record_is_only_identity());
    CHECK_FALSE(helix::AmsBackendAd5xIfs(nullptr, nullptr).lane_record_is_only_identity());
}

TEST_CASE("every backend's constant traits number tools from 1", "[ams][traits][tool_style]") {
    using helix::ui::ToolNumberStyle;
    struct Row {
        const char* name;
        BackendTraits traits;
    };
    const Row rows[] = {
        {"defaults", BackendTraits{}},
        {"Happy Hare", AmsBackendHappyHare::kTraits},
        {"AFC", AmsBackendAfc::kTraits},
        {"AD5X IFS", AmsBackendAd5xIfs::kTraits},
        {"CFS", helix::printer::AmsBackendCfs::kTraits},
        {"ACE", AmsBackendAce::kTraits},
        {"QIDI Box", AmsBackendQidi::kTraits},
        {"OpenAMS", AmsBackendOpenAms::kTraits},
        {"INDX", AmsBackendIndx::kIndxTraits},
        {"Tool changer", AmsBackendToolChanger::kTraits},
        {"Tool changer with feed", AmsBackendToolChanger::kTraitsWithFeed},
        {"Tool changer mount feed", AmsBackendToolChanger::kTraitsMountFeed},
        {"Snapmaker", AmsBackendSnapmaker::kTraits},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(row.traits.tool_number_style == ToolNumberStyle::Physical);
    }
    CHECK(AmsBackendMultiAce(nullptr, nullptr).tool_number_style() == ToolNumberStyle::Physical);
}

TEST_CASE("reset and recover are unavailable where they always refuse",
          "[ams][traits][reset_availability]") {
    AmsBackendQidi qidi(nullptr, nullptr);
    AmsBackendSnapmaker snapmaker(nullptr, nullptr);
    AmsBackendMultiAce multi_ace(nullptr, nullptr);
    AmsBackendLaneStatus lane_status(nullptr, nullptr);
    AmsBackendOpenAms openams_without_api(nullptr, nullptr);
    struct Row {
        const char* name;
        AmsBackend* backend;
    };
    const Row rows[] = {{"QIDI Box", &qidi},
                        {"Snapmaker U1", &snapmaker},
                        {"MultiACE", &multi_ace},
                        {"Lane Status", &lane_status},
                        {"OpenAMS without its UI API", &openams_without_api}};
    for (const Row& row : rows) {
        CAPTURE(row.name);
        CHECK_FALSE(row.backend->reset_available());
        CHECK_FALSE(row.backend->recover_available());
        CHECK(row.backend->reset().result == AmsResult::NOT_SUPPORTED);
        CHECK(row.backend->recover().result == AmsResult::NOT_SUPPORTED);
    }
}
