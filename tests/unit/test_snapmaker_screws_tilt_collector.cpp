// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "calibration_types.h"
#include "core/update_queue.h"
#include "printer_discovery.h"
#include "snapmaker_screws_tilt.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <json.hpp> // nlohmann/json from libhv
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix;
using json = nlohmann::json;

// AutoScrewsTiltCollector driven through the mock client
//
// The collector chains five dependent RPCs against the firmware, and the
// invariant these tests pin is the exit discipline: EVERY terminal path -
// success, a failed command anywhere in the chain, a refused plate check -
// releases the firmware's SCREWS_TILT_ADJUST state through the gated
// AUTO_SCREWS_TILT_ADJUST_EXIT. A leaked state makes unrelated filament
// operations refuse forever.
//
// Also pinned: the command order, the plate gate's fail-closed refusal
// (DETECT_BED_PLATE PRESENCE=0 is the verdict itself - its not-removed error
// refuses with instructions, and so does any error we cannot classify), the
// dialect dispatch in calculate_screws_tilt(), and connect-time
// reconciliation of a leftover state.

class AutoScrewsCollectorTestFixture : public LVGLTestFixture {
  public:
    AutoScrewsCollectorTestFixture()
        : mock_client_(MoonrakerClientMock::PrinterType::GENERIC_COREXY) {
        state_.init_subjects(false);
        // execute_gcode() halted gate would otherwise reject every command.
        state_.set_klippy_state_sync(helix::KlippyState::READY);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, state_);

        // The U1's module as the sole screws-tilt object is what makes the
        // dialect SnapmakerAuto.
        mock_client_.set_additional_objects({"auto_screws_tilt_adjust"});
        // The firmware holds the calibration state while the collector runs;
        // the gated exit asks about exactly this.
        mock_client_.set_object_status("machine_state_manager", {{"main_state", 8}});
    }

    ~AutoScrewsCollectorTestFixture() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        api_.reset();
    }

    /// The U1's probed points: a clearly tilted bed.
    void set_module_results() {
        mock_client_.set_object_status("auto_screws_tilt_adjust", {{"target_z", 0.4},
                                                                   {"base_point1", 0.15},
                                                                   {"base_point2", 0.55},
                                                                   {"base_point3", 0.325},
                                                                   {"base_point4", 0.575}});
    }

    void drop_held_state() {
        mock_client_.set_object_status("machine_state_manager", json::object());
    }

    [[nodiscard]] bool sent(const std::string& command) const {
        const auto& history = mock_client_.gcode_script_history();
        return std::find(history.begin(), history.end(), command) != history.end();
    }

    [[nodiscard]] bool sent_containing(const std::string& fragment) const {
        for (const auto& script : mock_client_.gcode_script_history()) {
            if (script.find(fragment) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    void start_collection() {
        api_->advanced().calculate_screws_tilt(
            [this](const std::vector<ScrewTiltResult>& screws) {
                captured_screw_count_ = screws.size();
                result_received_.store(true);
            },
            [this](const MoonrakerError& err) {
                captured_error_ = err.message;
                error_received_.store(true);
            });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    MoonrakerClientMock mock_client_;
    PrinterState state_;
    std::unique_ptr<MoonrakerAPI> api_;

    std::atomic<bool> result_received_{false};
    std::atomic<bool> error_received_{false};
    size_t captured_screw_count_ = 0;
    std::string captured_error_;
};

// The exit discipline

TEST_CASE_METHOD(AutoScrewsCollectorTestFixture,
                 "auto screws collector sends the gated exit on success",
                 "[calibration][screws_tilt][auto_screws]") {
    REQUIRE(mock_client_.hardware().screws_tilt_dialect() == ScrewsTiltDialect::SnapmakerAuto);
    set_module_results();

    start_collection();

    SECTION("the five commands run in order, then the state-gated exit") {
        REQUIRE(result_received_.load());
        REQUIRE_FALSE(error_received_.load());
        REQUIRE(captured_screw_count_ == 4);

        const auto& history = mock_client_.gcode_script_history();
        REQUIRE(history.size() == 5);
        REQUIRE(history[0] == snapmaker::screws_tilt::kCmdEntry);
        REQUIRE(history[1] == snapmaker::screws_tilt::kCmdHoming);
        // The plate gate is DETECT_BED_PLATE PRESENCE=0 itself: success means
        // the sheet is off, so the chain walks straight into probing.
        REQUIRE(history[2] == snapmaker::screws_tilt::kCmdDetectBedPlate);
        REQUIRE(history[3] == snapmaker::screws_tilt::kCmdProbeReferencePoints);
        REQUIRE(history[4] == snapmaker::screws_tilt::kCmdExit);
        REQUIRE_FALSE(sent_containing("AUTO_SCREWS_TILT_ADJUST_DETECT_PLATE"));
    }

    SECTION("no exit when the firmware state is not ours to leave") {
        // Re-run with the state object unreadable: the gated exit must hold
        // its fire rather than send the command the firmware macro would
        // throw on.
        mock_client_.clear_gcode_script_history();
        result_received_.store(false);
        drop_held_state();
        set_module_results();

        start_collection();

        REQUIRE(result_received_.load());
        REQUIRE_FALSE(sent(snapmaker::screws_tilt::kCmdExit));
    }
}

// The plate gate: fail closed, never probe through the sheet

TEST_CASE_METHOD(AutoScrewsCollectorTestFixture,
                 "auto screws plate gate classifies the DETECT_BED_PLATE verdict",
                 "[calibration][screws_tilt][auto_screws]") {
    set_module_results();

    struct Row {
        const char* error;
        const char* says;
        bool plate;
    };
    // An error we cannot classify also refuses: it is not evidence the sheet is off.
    const Row rows[] = {
        {"Klippy Host Error: '0003-0530-0000-0011: The plate has not been removed'",
         "Remove the PEI sheet", true},
        {"inductance coil fault", "inductance coil fault", false},
    };
    for (const Row& r : rows) {
        CAPTURE(r.error);
        mock_client_.clear_gcode_script_history();
        error_received_.store(false);
        mock_client_.force_next_gcode_error(MoonrakerErrorType::JSON_RPC_ERROR, r.error,
                                            "DETECT_BED_PLATE");

        start_collection();

        REQUIRE(error_received_.load());
        CHECK_FALSE(result_received_.load());
        CHECK(captured_error_.find(r.says) != std::string::npos);
        CHECK((captured_error_.find("Remove the PEI sheet") != std::string::npos) == r.plate);
        if (!r.plate) {
            CHECK(captured_error_.find("DETECT_BED_PLATE") != std::string::npos);
        }
        CHECK_FALSE(sent(snapmaker::screws_tilt::kCmdProbeReferencePoints));
        CHECK(sent(snapmaker::screws_tilt::kCmdExit));
    }
}

// Connect-time reconciliation of a leftover state

TEST_CASE_METHOD(AutoScrewsCollectorTestFixture,
                 "reconcile_on_connect clears stale states and leaves in-flight ones",
                 "[calibration][screws_tilt][auto_screws]") {
    const json held = {{"machine_state_manager", {{"main_state", 8}}}};
    struct Row {
        json snapshot;
        const char* probe_step;
        bool exits;
    };
    const Row rows[] = {
        {held, "adjust_idle", true},
        {held, "adjust_probing", false}, // work in flight is left to its driver
        {{{"machine_state_manager", {{"main_state", 0}}}}, "adjust_idle", false},
        {json::object(), "adjust_idle", false},
    };
    for (const Row& r : rows) {
        CAPTURE(r.snapshot.dump(), r.probe_step);
        mock_client_.clear_gcode_script_history();
        mock_client_.set_object_status("auto_screws_tilt_adjust", {{"probe_step", r.probe_step}});

        snapmaker::screws_tilt::reconcile_on_connect(mock_client_, r.snapshot);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        if (r.exits) {
            // The macro exit restores idle_timeout, clears probe_step and lifts Z; the
            // bare EXIT_TO_IDLE form leaves heaters and steppers never idling out.
            CHECK(sent(snapmaker::screws_tilt::kCmdExit));
            CHECK_FALSE(sent_containing("EXIT_TO_IDLE REQ_FROM_STATE"));
        } else {
            CHECK(mock_client_.gcode_script_history().empty());
        }
    }
}

// Mapping the Snapmaker U1 [auto_screws_tilt_adjust] status object
//
// The U1 replaces upstream SCREWS_TILT_CALCULATE with a firmware module whose
// result arrives as a status object instead of console lines. These tests pin
// the mapping from that object to the ScrewTiltResult set the rest of the
// screws-tilt UI already consumes:
//
//   - diff_mm = target_z - base_point_i; positive renders CW, negative CCW
//     (the same sign convention as upstream, which uses z_base - z)
//   - target_z is read from the status field, never recomputed from the base
//     points: the firmware's adjust_screws path re-derives it as a midrange
//     after a tuning round, so the field is not always the mean
//   - magnitude in clock-minutes via screw_minutes_for_mm(mm, pitch)
//   - NO screw is a reference: upstream picks screw1 as a zero base, Snapmaker
//     measures every screw against the MEAN of the four (target_z), so there
//     is no base screw to exempt from adjustment
//   - z_height is the probed base_point_i
//   - a missing/null base_point or target_z is an error, never a screw silently
//     zeroed to read as a level bed
//
// Coordinates and names come from configfile.settings.auto_screws_tilt_adjust
// (screw1..4 as [x, y] or "x,y", and screw1_name..4_name).

namespace {

// The U1's coordinates and names. Klipper's settings carry a getfloatlist as [x, y];
// screw4 is in the raw config form, which reads the same.
const json kU1ConfigSection = {
    {"screw1", {15.0, 15.0}},
    {"screw2", {255.0, 15.0}},
    {"screw3", {255.0, 255.0}},
    {"screw4", "15,255"},
    {"screw1_name", "front left screw"},
    {"screw2_name", "front right screw"},
    {"screw3_name", "rear right screw"},
    {"screw4_name", "rear left screw"},
};

/// A status object in the shape the U1 publishes. target_z is the mean of the
/// four base points, as the firmware defines it.
json make_status(float target_z, float base1, float base2, float base3, float base4) {
    return {
        {"target_z", target_z},
        {"base_point1", base1},
        {"base_point2", base2},
        {"base_point3", base3},
        {"base_point4", base4},
        // Fields the mapper must tolerate without needing; a parser that
        // rejects the payload because of them would break on every real U1.
        {"min_z", base1},
        {"max_z", base4},
        {"current_point", 4},
    };
}

/**
 * A clearly tilted bed: diffs of +0.25 / -0.15 / +0.075 / -0.175 mm about the
 * mean. Signed minutes on an M3 (0.5mm) pitch: +30 / -18 / +9 / -21.
 */
const json kTiltedStatus = [] { return make_status(0.4f, 0.15f, 0.55f, 0.325f, 0.575f); }();

/// The same bed within 0.015mm of level: diffs of ±0.015 / ±0.010 mm.
const json kLevelStatus = [] { return make_status(0.4f, 0.385f, 0.415f, 0.39f, 0.41f); }();

} // namespace

// The U1's wheel thread is unknown, so the verdict must not depend on the pitch (M3 and
// M6 are the extremes of Klipper's table); the spread in minutes does.
TEST_CASE("parse_auto_screws_tilt verdicts are invariant to thread pitch",
          "[calibration][screws_tilt][auto_screws]") {
    for (const auto& [status, verdict] :
         {std::pair{kTiltedStatus, ScrewLevelVerdict::NEEDS_ADJUSTMENT},
          {kLevelStatus, ScrewLevelVerdict::LEVEL}}) {
        CAPTURE(status.dump());
        const auto m3 = parse_auto_screws_tilt(status, kU1ConfigSection, kScrewPitchM3Mm);
        const auto m6 = parse_auto_screws_tilt(status, kU1ConfigSection, kScrewPitchM6Mm);
        REQUIRE(m3.ok());
        REQUIRE(m6.ok());
        const ScrewLevelReport r3 = evaluate_screw_level(m3.screws, kScrewPitchM3Mm);
        const ScrewLevelReport r6 = evaluate_screw_level(m6.screws, kScrewPitchM6Mm);
        CHECK(r3.verdict == verdict);
        CHECK(r6.verdict == verdict);
        CHECK(r3.spread_minutes != r6.spread_minutes);
    }
}

// Held-state predicate: is a leftover calibration state safe to clear?

TEST_CASE("auto_screws stale_calibration_state decides a held state is safe to clear",
          "[calibration][screws_tilt][auto_screws]") {
    using helix::snapmaker::screws_tilt::kMainStateScrewsTiltAdjust;
    using helix::snapmaker::screws_tilt::stale_calibration_state;

    SECTION("a terminal or never-started probe step is stale") {
        for (const char* step :
             {"adjust_idle", "adjust_complete", "adjust_failed", "adjust_homing_failed",
              "adjust_plate_detection_error", "adjust_aborted"}) {
            CAPTURE(step);
            REQUIRE(stale_calibration_state(kMainStateScrewsTiltAdjust, step));
        }
    }

    SECTION("every other probe step means work in flight - never stale") {
        for (const char* step :
             {"adjust_start", "adjust_homing", "adjust_homing_done", "adjust_plate_detecting",
              "adjust_plate_detected", "adjust_reset_to_initial", "adjust_probe_refpoint",
              "adjust_refpoint_done", "adjust_aborting", "adjust_probing", "adjust_wait_manual",
              "adjust_next_point_adjust", "adjust_verify"}) {
            CAPTURE(step);
            REQUIRE_FALSE(stale_calibration_state(kMainStateScrewsTiltAdjust, step));
        }
    }

    SECTION("an unknown probe step is not stale") {
        REQUIRE_FALSE(stale_calibration_state(kMainStateScrewsTiltAdjust, "adjust_bogus"));
        REQUIRE_FALSE(stale_calibration_state(kMainStateScrewsTiltAdjust, ""));
    }

    SECTION("a main_state that is not SCREWS_TILT_ADJUST is never ours to clear") {
        REQUIRE_FALSE(stale_calibration_state(0, "adjust_idle"));
        REQUIRE_FALSE(stale_calibration_state(3, "adjust_complete"));
    }
}

// Field accessors over status snapshots and query responses

namespace {

/// Shape of a printer.objects.query response carrying @p status.
json query_response(const json& status) {
    return {{"result", {{"status", status}}}};
}

} // namespace

TEST_CASE("auto_screws results_from_query maps a probe-result query response",
          "[calibration][screws_tilt][auto_screws]") {
    using helix::snapmaker::screws_tilt::results_from_query;

    SECTION("status object plus configfile section map to screw results") {
        const json response = query_response(
            {{helix::snapmaker::screws_tilt::kModuleName, kTiltedStatus},
             {"configfile", {{"settings", {{"auto_screws_tilt_adjust", kU1ConfigSection}}}}}});
        const AutoScrewsTiltResults res = results_from_query(response);
        REQUIRE(res.ok());
        REQUIRE(res.screws.size() == 4);
        REQUIRE(res.screws[0].screw_name == "front left screw");
        CHECK(std::pair(res.screws[1].x_pos, res.screws[3].y_pos) == std::pair(255.0f, 255.0f));
    }

    SECTION("a missing configfile section still maps - coords and names are optional") {
        const json response =
            query_response({{helix::snapmaker::screws_tilt::kModuleName, kTiltedStatus}});

        const AutoScrewsTiltResults res = results_from_query(response);
        REQUIRE(res.ok());
        REQUIRE(res.screws.size() == 4);
        REQUIRE(res.screws[0].screw_name.empty());
    }

    SECTION("a missing status object is an error, never an empty level bed") {
        const AutoScrewsTiltResults res =
            results_from_query(query_response({{"configfile", json::object()}}));
        REQUIRE_FALSE(res.ok());
        REQUIRE(res.screws.empty());
        REQUIRE(evaluate_screw_level(res.screws, kScrewPitchM3Mm).verdict ==
                ScrewLevelVerdict::PARSE_ERROR);
    }
}
