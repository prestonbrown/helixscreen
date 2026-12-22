// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Capability questions the real backends answer from constants, and the optional
// interfaces each one implements.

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
         .insert = &afc,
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
        {.backend = &mock, .gates = &mock, .dryer = &mock, .routing = &mock},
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
        if (row.dryer == nullptr) {
            // Asked about a unit index that does not exist either.
            const DryerInfo dryer = dryer_info(*row.backend, 3);
            CHECK_FALSE(dryer.supported);
            CHECK_FALSE(dryer.active);
        }
    }
    // No capability and no narration template: the sidebar's coarse fallback.
    CHECK(operation_step_model(mock, StepOperationType::LOAD_SWAP).steps.empty());
    CHECK(operation_step_index_subject(mock, StepOperationType::LOAD_SWAP) == nullptr);
    CHECK_FALSE(dryer_info(afc, 0).supported);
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

// The traits that change what moves or what is saved: whether the bypass toggle
// may chain an unload, who raises a runout, and who owns a lane's identity.
TEST_CASE("chaining, runout and identity traits match the table",
          "[ams][traits][runout_traits][box_wins]") {
    struct Row {
        const char* name;
        BackendTraits traits;
        bool allows_implicit_chaining;
        bool raises_runout_fault;
        bool raises_runout_fault_during_job;
        bool parks_off_toolhead_when_idle;
        bool owns_lane_identity;
    };
    const Row rows[] = {
        {"Happy Hare", AmsBackendHappyHare::kTraits, false, true, true, false, false},
        {"AFC", AmsBackendAfc::kTraits, false, true, true, false, false},
        {"AD5X IFS", AmsBackendAd5xIfs::kTraits, true, true, false, true, false},
        {"CFS", helix::printer::AmsBackendCfs::kTraits, true, true, true, true, true},
        {"ACE", AmsBackendAce::kTraits, true, false, false, false, false},
        {"QIDI Box", AmsBackendQidi::kTraits, true, false, false, false, false},
        {"OpenAMS", AmsBackendOpenAms::kTraits, true, false, false, false, false},
        {"Tool changer", AmsBackendToolChanger::kTraits, true, false, false, false, false},
        {"Snapmaker", AmsBackendSnapmaker::kTraits, true, false, false, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(row.traits.allows_implicit_chaining == row.allows_implicit_chaining);
        CHECK(row.traits.raises_runout_fault == row.raises_runout_fault);
        CHECK(row.traits.raises_runout_fault_during_job == row.raises_runout_fault_during_job);
        CHECK(row.traits.parks_filament_off_toolhead_when_idle == row.parks_off_toolhead_when_idle);
        CHECK(row.traits.firmware_owns_lane_identity == row.owns_lane_identity);
    }
}

// The backends that raise a runout fault pin that trait beside the runout fixture that proves
// they raise it (the [runout_traits] cases in their own test files). These are the other side:
// a backend with no runout fault of its own must produce no error event for a runout, or the
// generic modal would be silenced with nothing put in its place.
TEST_CASE("runout_fault_traits_match_the_error_hooks", "[ams][traits][runout_traits]") {
    const std::string runout_line = "!! Filament runout";

    // ACE has no error hook, OpenAMS raises faults of its manager, Snapmaker
    // classifies only the missing-type refusal, a tool changer dock faults.
    AmsBackendAce ace(nullptr, nullptr);
    AmsBackendOpenAms openams(nullptr, nullptr);
    AmsBackendSnapmaker snapmaker(nullptr, nullptr);
    AmsBackendToolChanger tool_changer(nullptr, nullptr);
    for (const AmsBackend* silent :
         {static_cast<const AmsBackend*>(&ace), static_cast<const AmsBackend*>(&openams),
          static_cast<const AmsBackend*>(&snapmaker),
          static_cast<const AmsBackend*>(&tool_changer)}) {
        INFO(ams_type_to_string(silent->get_type()));
        CHECK_FALSE(silent->classify_error(runout_line, paused_job()).has_value());
        CHECK_FALSE(silent->current_error().has_value());
    }

    // QIDI Box reports a blocked slot with a dismiss-only dialog.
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

TEST_CASE("Keep Spool Info on Eject applies where the lane record is the only identity",
          "[ams][capabilities][keep_spool]") {
    CHECK(helix::AmsBackendToolChanger(nullptr, nullptr).lane_record_is_only_identity());
    // Firmware that holds the spool decides an eject itself.
    CHECK_FALSE(helix::AmsBackendAfc(nullptr, nullptr).lane_record_is_only_identity());
    CHECK_FALSE(helix::AmsBackendHappyHare(nullptr, nullptr).lane_record_is_only_identity());
    CHECK_FALSE(helix::AmsBackendAd5xIfs(nullptr, nullptr).lane_record_is_only_identity());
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
