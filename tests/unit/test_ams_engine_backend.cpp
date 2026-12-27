// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The rules AmsEngineBackend decides for every backend on it, over a backend that
// does nothing but answer its questions. What one firmware is sent is that backend's test.

#include "../helix_test_fixture.h"
#include "../test_helpers/ams_job_test_access.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/scoped_language.h"
#include "ams_engine_backend.h"
#include "core/update_queue.h"
#include "filament_slot_override_store.h"
#include "lane_source_store.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using Error = MoonrakerErrorType;

namespace {

MoonrakerError error(Error type, const std::string& message = "") {
    MoonrakerError err;
    err.type = type;
    err.message = message;
    return err;
}

class PlainBackend : public AmsEngineBackend {
  public:
    struct Sent {
        std::string gcode;
        SharedCallback<void()> done;
        SharedCallback<void(const MoonrakerError&)> refused;
    };
    std::vector<Sent> sent;
    std::vector<std::string> events;
    bool connected = true;
    bool keeps_record = true;
    bool holds_nozzle_temp = false;
    bool firmware_ends = false;
    std::optional<AmsError> left_out;
    JobVerdict verdict;
    std::vector<std::string> unwind;
    bool console_explains = false;
    int edits_under_way = 0;
    std::vector<JobOutcome> ended;
    DryerInfo dryer{.supported = true, .active = false};
    EngineDryer dryers{*this};

    PlainBackend() : AmsEngineBackend(nullptr, nullptr) {
        running_ = true;
        AmsUnit unit;
        unit.slot_count = 2;
        unit.slots.resize(2);
        system_info_.units.push_back(unit);
        system_info_.total_slots = 2;
        set_event_callback(
            [this](const std::string& event, const std::string&) { events.push_back(event); });
    }

    void ran(std::size_t i) {
        sent.at(i).done();
        ui::UpdateQueue::instance().drain();
    }
    void failed(std::size_t i, const MoonrakerError& err) {
        sent.at(i).refused(err);
        ui::UpdateQueue::instance().drain();
    }
    void firmware_does(AmsAction action, const std::string& word = {}) {
        std::lock_guard<std::mutex> lock(mutex_);
        report_action_locked(action, -1, word);
    }
    void firmware_says(const std::string& detail) {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.operation_detail = detail;
    }
    void minutes_pass(int minutes) {
        std::lock_guard<std::mutex> lock(mutex_);
        AmsJobTestAccess::since(job_) -= std::chrono::minutes(minutes);
    }
    bool put_in(std::optional<bool> present) {
        std::lock_guard<std::mutex> lock(mutex_);
        return spool_put_in_locked(0, present);
    }
    void dryer_reads(bool active, int minutes_left) {
        std::lock_guard<std::mutex> lock(mutex_);
        dryer.active = active;
        dryer.remaining_min = minutes_left;
        watch_dryer_locked(0, dryer);
    }
    /// The lane laid over a frame that states @p nozzle_temp.
    SlotInfo overlaid(int nozzle_temp) {
        std::lock_guard<std::mutex> lock(mutex_);
        SlotInfo frame = *cached_slot_locked(0);
        frame.nozzle_temp_min = frame.nozzle_temp_max = nozzle_temp;
        overlay_lane_locked(0, frame);
        return frame;
    }
    std::string recorded_material() {
        std::lock_guard<std::mutex> lock(mutex_);
        return overrides_.count(0) != 0 ? overrides_.at(0).material : std::string("none");
    }
    void keep_records_in(std::unique_ptr<ams::FilamentSlotOverrideStore> store) {
        override_store_ = std::move(store);
    }
    bool announced(const char* event) const {
        return std::find(events.begin(), events.end(), event) != events.end();
    }

    AmsError execute_gcode(const std::string& gcode, SharedCallback<void()> done,
                           SharedCallback<void(const MoonrakerError&)> refused, bool) override {
        sent.push_back({gcode, std::move(done), std::move(refused)});
        return connected ? AmsErrorHelper::success() : AmsErrorHelper::not_connected("test");
    }

    AmsType get_type() const override {
        return AmsType::OPENAMS;
    }
    AmsError can_set_tool_mapping(int, int) const override {
        return AmsErrorHelper::not_supported("Tool mapping");
    }
    PathTopology get_topology() const override {
        return PathTopology::HUB;
    }
    PathSegment get_filament_segment() const override {
        return PathSegment::NONE;
    }
    PathSegment get_slot_filament_segment(int) const override {
        return PathSegment::NONE;
    }
    PathSegment infer_error_segment() const override {
        return PathSegment::NONE;
    }

  protected:
    void handle_status(const nlohmann::json&) override {}
    const char* backend_log_tag() const override {
        return "[AMS Plain]";
    }
    AmsError plan_job_locked(const JobRequest& want, JobPlan& plan) const override {
        switch (want.kind) {
        case JobKind::Load:
            plan = {"LOAD", AmsAction::LOADING, want.target, kEventLoadComplete};
            plan.unwind = unwind;
            plan.refusal_report = console_explains ? RefusalReport::Console : RefusalReport::Both;
            break;
        case JobKind::Unload:
            plan = {"UNLOAD", AmsAction::UNLOADING};
            plan.firmware_phases = true;
            plan.firmware_ends = firmware_ends;
            break;
        case JobKind::BypassOn:
            plan.gcode = "BYPASS";
            plan.needs_idle = true;
            break;
        case JobKind::BypassOff: // nothing to do
            break;
        case JobKind::Cancel:
            plan.gcode = "CANCEL";
            break;
        case JobKind::Recover:
            plan.gcode = "RECOVER";
            break;
        default:
            return not_offered(want);
        }
        return AmsErrorHelper::success();
    }
    ams::EditPlan plan_edit_locked(int, const SlotInfo&, const SlotInfo&) const override {
        ams::EditPlan plan;
        plan.record = keeps_record;
        plan.command = "EDIT";
        plan.left_out = left_out;
        return plan;
    }
    AmsError send_edit(int, const std::string& command, SharedCallback<void()> taken,
                       SharedCallback<void(const MoonrakerError&)> refused) override {
        return execute_gcode(command, std::move(taken), std::move(refused), true);
    }
    JobVerdict judge_job_locked(const JobPlan&, JobOutcome) override {
        return verdict;
    }
    void on_job_ended_locked(JobKind, const JobPlan&, JobOutcome outcome) override {
        ended.push_back(outcome);
    }
    std::function<void()> on_edit_started_locked(int, const SlotInfo&, const SlotInfo&) override {
        ++edits_under_way;
        return [this] { --edits_under_way; };
    }
    bool firmware_holds_nozzle_temp_locked() const override {
        return holds_nozzle_temp;
    }
    std::optional<DryerInfo> dryer_locked(int unit) const override {
        return unit == 0 ? std::optional(dryer) : std::nullopt;
    }
    AmsError dryer_start_gcode_locked(const DryingRequest&, std::string& gcode) const override {
        gcode = "DRY";
        return AmsErrorHelper::success();
    }
    AmsError dryer_stop_gcode_locked(int, std::string& gcode) const override {
        gcode = "DRY_STOP";
        return AmsErrorHelper::success();
    }
};

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "Engine: a job ends as its answer says", "[ams][ams_engine]") {
    PlainBackend backend;
    REQUIRE(backend.load_filament(1).success());
    REQUIRE(backend.get_current_action() == AmsAction::LOADING);
    REQUIRE(backend.get_system_info().pending_target_slot == 1);
    CHECK(backend.load_filament(0).result == AmsResult::BUSY);

    AmsAction action = AmsAction::IDLE;
    std::string detail;
    bool completed = false;
    bool stopped = false;
    SECTION("ran") {
        backend.ran(0);
        completed = true;
    }
    SECTION("rejected by Klipper") {
        backend.failed(0, error(Error::JSON_RPC_ERROR, "Must home axis first"));
        action = AmsAction::ERROR;
        detail = "Must home axis first";
    }
    SECTION("never sent") {
        backend.failed(0, error(Error::NOT_READY, "Printer is busy"));
        action = AmsAction::ERROR;
        detail = "Printer is busy";
        stopped = true;
    }
    SECTION("the printer went away") {
        backend.failed(0, error(Error::JSON_RPC_ERROR, "Klippy Disconnected"));
        stopped = true;
    }
    SECTION("timed out: not over until Klipper is through the script") {
        backend.failed(0, error(Error::TIMEOUT));
        REQUIRE(backend.sent.size() == 2);
        CHECK(backend.sent[1].gcode == "M400");
        backend.failed(1, error(Error::TIMEOUT));
        CHECK(backend.get_current_action() == AmsAction::LOADING);
        backend.ran(2);
    }
    const auto info = backend.get_system_info();
    CHECK(info.action == action);
    CHECK(info.pending_target_slot == -1);
    CHECK(info.operation_detail == detail);
    CHECK(info.operation_stopped == stopped);
    CHECK(backend.announced(AmsBackend::kEventLoadComplete) == completed);
}

TEST_CASE_METHOD(HelixTestFixture, "Engine: the backend's verdict on a job outranks its answer",
                 "[ams][ams_engine]") {
    PlainBackend backend;
    AmsAction action = AmsAction::IDLE;
    SECTION("nothing moved, whatever Klipper says") {
        backend.verdict = {JobVerdict::Kind::Failed, "No filament arrived"};
        REQUIRE(backend.load_filament(0).success());
        backend.ran(0);
        action = AmsAction::ERROR;
    }
    SECTION("stopped on purpose is no error") {
        backend.verdict = {JobVerdict::Kind::Stopped, {}};
        REQUIRE(backend.load_filament(0).success());
        backend.failed(0, error(Error::JSON_RPC_ERROR, "stopped"));
        CHECK(backend.get_system_info().operation_stopped);
    }
    CHECK(backend.get_system_info().action == action);
    CHECK(backend.get_system_info().operation_detail == backend.verdict.why);
    CHECK_FALSE(backend.announced(AmsBackend::kEventLoadComplete));
}

TEST_CASE_METHOD(HelixTestFixture, "Engine: a script that may have stopped short is unwound",
                 "[ams][ams_engine]") {
    PlainBackend backend;
    backend.console_explains = GENERATE(false, true);
    backend.unwind = {"RESTORE_FAN", "RESTORE_STATE"};
    REQUIRE(backend.load_filament(0).success());
    backend.ran(0);
    CHECK(backend.sent.size() == 1);

    REQUIRE(backend.load_filament(0).success());
    backend.failed(1, error(Error::JSON_RPC_ERROR, "refused"));
    REQUIRE(backend.sent.size() == 4);
    CHECK(backend.sent[2].gcode == "RESTORE_FAN");
    CHECK(backend.sent[3].gcode == "RESTORE_STATE");

    // An ERROR the console explains stays only until the screen has seen it.
    CHECK(backend.get_current_action() == AmsAction::ERROR);
    ui::UpdateQueue::instance().drain();
    CHECK(backend.get_current_action() ==
          (backend.console_explains ? AmsAction::IDLE : AmsAction::ERROR));
    CHECK(backend.failure_reported_by_firmware() == backend.console_explains);
    REQUIRE(backend.load_filament(0).success());
    CHECK_FALSE(backend.failure_reported_by_firmware());
}

TEST_CASE_METHOD(HelixTestFixture, "Engine: a job that cannot be sent leaves only its return value",
                 "[ams][ams_engine]") {
    PlainBackend backend;
    backend.connected = false;
    CHECK_FALSE(backend.load_filament(1).success());
    CHECK(backend.get_current_action() == AmsAction::IDLE);
    CHECK(backend.get_system_info().pending_target_slot == -1);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "Engine: a restart ends the job, and its late answer ends no other",
                 "[ams][ams_engine]") {
    PlainBackend backend;
    REQUIRE(backend.load_filament(0).success());
    backend.on_klipper_restarted();
    backend.firmware_does(AmsAction::IDLE); // the first frame after it
    CHECK(backend.get_current_action() == AmsAction::IDLE);
    CHECK(backend.get_system_info().pending_target_slot == -1);

    REQUIRE(backend.load_filament(1).success());
    backend.failed(0, error(Error::JSON_RPC_ERROR, "late"));
    CHECK(backend.get_current_action() == AmsAction::LOADING);
    CHECK(backend.get_system_info().pending_target_slot == 1);

    backend.failed(1, error(Error::JSON_RPC_ERROR, "refused"));
    REQUIRE(backend.get_current_action() == AmsAction::ERROR);
    backend.on_klipper_restarted();
    CHECK(backend.get_current_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(HelixTestFixture, "Engine: the firmware moves a job between its phases only",
                 "[ams][ams_engine]") {
    PlainBackend backend;
    REQUIRE(backend.unload_active_filament().success());
    backend.firmware_does(AmsAction::CUTTING);
    CHECK(backend.get_current_action() == AmsAction::CUTTING);
    backend.firmware_does(AmsAction::IDLE);
    CHECK(backend.get_current_action() == AmsAction::UNLOADING);

    SECTION("a phase ends with the script") {
        backend.firmware_does(AmsAction::CUTTING);
        backend.ran(0);
        CHECK(backend.get_current_action() == AmsAction::IDLE);
        CHECK(backend.ended == std::vector<JobOutcome>{JobOutcome::Ran});
    }
    SECTION("an error waits for the end, and only the firmware takes it back") {
        backend.firmware_does(AmsAction::ERROR);
        CHECK(backend.get_current_action() == AmsAction::UNLOADING);
        backend.ran(0);
        CHECK(backend.clear_fault(-1).result == AmsResult::NOT_SUPPORTED);
        CHECK(backend.get_current_action() == AmsAction::ERROR);
    }
    SECTION("a stopped backend waits for nothing") {
        backend.stop();
        CHECK(backend.get_current_action() == AmsAction::IDLE);
    }
    SECTION("a job that needs an idle system is refused") {
        CHECK(backend.enable_bypass().result == AmsResult::BUSY);
        backend.ran(0);
        CHECK(backend.enable_bypass().success());
        CHECK(backend.sent.back().gcode == "BYPASS");
        const auto sent = backend.sent.size();
        CHECK(backend.disable_bypass().success()); // nothing to do, so nothing goes out
        CHECK(backend.sent.size() == sent);
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "Engine: a firmware that ends its own work is believed over the answer",
                 "[ams][ams_engine]") {
    PlainBackend backend;
    backend.firmware_ends = true;
    REQUIRE(backend.unload_active_filament().success());
    backend.firmware_does(AmsAction::ERROR);
    CHECK(backend.get_current_action() == AmsAction::ERROR);
    backend.firmware_does(AmsAction::CUTTING);
    backend.failed(0, error(Error::JSON_RPC_ERROR, "busy"));
    CHECK(backend.get_current_action() == AmsAction::CUTTING);
    backend.firmware_does(AmsAction::IDLE);
    CHECK(backend.get_system_info().operation_detail == "busy");
    CHECK(backend.get_current_action() == AmsAction::ERROR);
}

TEST_CASE_METHOD(HelixTestFixture, "Engine: a spool is put in only where a bay was seen empty",
                 "[ams][ams_engine]") {
    PlainBackend backend;
    CHECK_FALSE(backend.put_in(true)); // the first look
    CHECK_FALSE(backend.put_in(false));
    CHECK_FALSE(backend.put_in(std::nullopt));
    CHECK(backend.put_in(true));
    CHECK_FALSE(backend.put_in(true));
}

TEST_CASE_METHOD(HelixTestFixture, "Engine: a failure stands until it is answered",
                 "[ams][ams_engine]") {
    PlainBackend backend;
    REQUIRE(backend.load_filament(1).success());
    backend.failed(0, error(Error::JSON_RPC_ERROR, "jam"));
    backend.firmware_does(AmsAction::IDLE);
    REQUIRE(backend.get_current_action() == AmsAction::ERROR);

    SECTION("dismissed") {
        REQUIRE(backend.clear_fault(-1).success());
        CHECK(backend.get_current_action() == AmsAction::IDLE);
        CHECK(backend.sent.size() == 1);
    }
    SECTION("by the next operation") {
        REQUIRE(backend.load_filament(1).success());
        backend.ran(1);
        CHECK(backend.get_current_action() == AmsAction::IDLE);
    }
    SECTION("by work the printer starts itself") {
        backend.firmware_does(AmsAction::LOADING);
        CHECK(backend.get_system_info().operation_detail.empty());
        backend.firmware_does(AmsAction::IDLE);
        CHECK(backend.get_current_action() == AmsAction::IDLE);
    }
    SECTION("by a recovery that ran, not by one that was rejected") {
        REQUIRE(backend.recover().success());
        backend.failed(1, error(Error::JSON_RPC_ERROR, "still jammed"));
        CHECK(backend.get_current_action() == AmsAction::ERROR);
        REQUIRE(backend.recover().success());
        backend.ran(2);
        CHECK(backend.get_current_action() == AmsAction::IDLE);
        CHECK(backend.get_system_info().operation_detail.empty());
    }
}

TEST_CASE_METHOD(HelixTestFixture, "Engine: an action the firmware never ends reads as an error",
                 "[ams][ams_engine][timeout][i18n]") {
    PlainBackend backend;
    const auto action = [&backend] { return backend.get_system_info().action; };

    SECTION("not while a script of ours is out, and not a pause") {
        REQUIRE(backend.unload_active_filament().success());
        backend.firmware_does(AmsAction::CUTTING);
        backend.minutes_pass(60);
        CHECK(action() == AmsAction::CUTTING);
        backend.ran(0);
        CHECK(action() == AmsAction::IDLE);
        backend.firmware_does(AmsAction::PAUSED);
        backend.minutes_pass(60);
        CHECK(action() == AmsAction::PAUSED);
    }
    SECTION("until the firmware says something else, or the user clears it") {
        backend.firmware_says("Loading");
        backend.firmware_does(AmsAction::LOADING, "Loading");
        backend.minutes_pass(14);
        CHECK(action() == AmsAction::LOADING);
        backend.minutes_pass(2);
        CHECK(action() == AmsAction::ERROR);
        CHECK(backend.get_system_info().operation_detail == "Loading (timed out)");

        // Every frame repeats the word.
        ScopedLanguage fr("fr");
        backend.refresh_translated_texts();
        backend.firmware_does(AmsAction::LOADING, "Loading");
        CHECK(action() == AmsAction::ERROR);
        CHECK(backend.get_system_info().operation_detail == "Chargement (délai dépassé)");

        SECTION("another word for the same action") {
            backend.firmware_does(AmsAction::LOADING, "Loading Hub");
            CHECK(action() == AmsAction::LOADING);
        }
        SECTION("cleared, it has its whole budget again") {
            backend.clear_fault(-1);
            CHECK(action() == AmsAction::LOADING);
            backend.minutes_pass(14);
            CHECK(action() == AmsAction::LOADING);
        }
        SECTION("Klipper restarts") {
            backend.on_klipper_restarted();
            CHECK(action() == AmsAction::IDLE);
        }
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "Engine: recover reaches a busy printer, cancel only the firmware's own run",
                 "[ams][ams_engine]") {
    PlainBackend backend;
    backend.firmware_does(AmsAction::LOADING);
    CHECK(backend.can_cancel_operation());
    CHECK(backend.cancel().success());
    backend.firmware_does(AmsAction::IDLE);

    REQUIRE(backend.load_filament(1).success());
    CHECK_FALSE(backend.can_cancel_operation());
    CHECK(backend.cancel().result == AmsResult::BUSY);
    CHECK(backend.recover().success());
    CHECK(backend.sent.back().gcode == "RECOVER");
    // The recovery runs unseen beside the load.
    backend.ran(2);
    CHECK(backend.get_current_action() == AmsAction::LOADING);
    CHECK_FALSE(backend.reset_available());
}

TEST_CASE_METHOD(HelixTestFixture, "Engine: a refused edit goes back whole, a timed out one stands",
                 "[ams][ams_engine]") {
    MockPrinter printer;
    test::RegisteredBackend<PlainBackend> backend;
    backend->keep_records_in(
        std::make_unique<ams::FilamentSlotOverrideStore>(&printer.api, "test"));
    // What an app that dies now finds at its next start.
    const auto saved_material = [&] {
        ui::UpdateQueue::instance().drain_until_empty();
        return printer.client.mock_db_get("lane_data", "lane1").value("material", "none");
    };
    const auto edit_to = [&](const char* material) {
        const SlotInfo before = backend->get_slot_info(0);
        SlotInfo edited = before;
        edited.material = material;
        REQUIRE(backend->commit_user_edit(0, before, edited).success());
        CHECK(backend->get_slot_info(0).material == material);
    };
    edit_to("PLA");
    REQUIRE(backend->recorded_material() == "PLA");
    backend->ran(0);
    REQUIRE(saved_material() == "PLA");
    backend->edits_under_way = 0;

    SECTION("lane and record") {
        edit_to("PETG");
        CHECK(backend->recorded_material() == "PETG");
        CHECK(saved_material() == "PLA");
        backend->failed(1, error(Error::JSON_RPC_ERROR, "no"));
        CHECK(backend->recorded_material() == "PLA");
        CHECK(saved_material() == "PLA");
        CHECK(backend->edits_under_way == 0);
        CHECK_FALSE(ams::lane_sources(backend->lane_id(0)).pending.has_value());
    }
    SECTION("another spool put in before the answer: the old record stays gone") {
        edit_to("PETG");
        backend->clear_slot_override(0);
        backend->on_spool_replaced(0);
        backend->failed(1, error(Error::JSON_RPC_ERROR, "no"));
        CHECK(backend->get_slot_info(0).material == "PLA"); // the printer's own
        CHECK(backend->recorded_material() == "none");
        ui::UpdateQueue::instance().drain_until_empty();
        CHECK(printer.client.mock_db_get("lane_data", "lane1").is_null());
    }
    SECTION("timed out") {
        edit_to("PETG");
        // The record refresh reads the old record back meanwhile.
        backend->refresh_lane_records();
        ui::UpdateQueue::instance().drain_until_empty();
        backend->failed(1, error(Error::TIMEOUT));
        CHECK(backend->edits_under_way == 1);
        CHECK(backend->recorded_material() == "PETG");
        CHECK(saved_material() == "PETG");
    }
    SECTION("kept on the printer's side only") {
        backend->keeps_record = false;
        edit_to("PETG");
        CHECK(backend->recorded_material() == "PLA");
    }
    SECTION("saved, and the part the printer cannot take is said") {
        backend->left_out = AmsErrorHelper::material_not_sendable("PETG", /*rest_saved=*/true);
        const SlotInfo before = backend->get_slot_info(0);
        SlotInfo edited = before;
        edited.material = "PETG";
        CHECK(backend->commit_user_edit(0, before, edited).partially_applied);
        CHECK(backend->recorded_material() == "PETG");
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "Engine: the record's nozzle temperature stands unless the firmware keeps one",
                 "[ams][ams_engine]") {
    test::RegisteredBackend<PlainBackend> backend;
    const SlotInfo before = backend->get_slot_info(0);
    SlotInfo edited = before;
    edited.material = "PLA";
    edited.nozzle_temp_min = edited.nozzle_temp_max = 231;
    REQUIRE(backend->commit_user_edit(0, before, edited).success());
    const bool firmware = GENERATE(false, true);
    backend->holds_nozzle_temp = firmware;
    CHECK(backend->overlaid(215).nozzle_temp_max == (firmware ? 215 : 231));
}

TEST_CASE_METHOD(HelixTestFixture, "Engine: only its own stop, once run, ends a dryer cycle",
                 "[ams][ams_engine][dryer]") {
    PlainBackend backend;
    REQUIRE(backend.dryers.start_drying(50.0f, 120).success());
    backend.ran(0);
    backend.dryer_reads(true, 90);
    const auto cycle_min = [&] {
        CHECK(backend.dryers.get_dryer_info().active);
        return backend.dryers.get_dryer_info().duration_min;
    };
    REQUIRE(cycle_min() == 120);

    SECTION("a refused stop") {
        REQUIRE(backend.dryers.stop_drying().success());
        backend.failed(1, error(Error::JSON_RPC_ERROR, "no"));
        CHECK(cycle_min() == 120);
    }
    SECTION("a stop whose answer timed out") {
        REQUIRE(backend.dryers.stop_drying().success());
        backend.failed(1, error(Error::TIMEOUT));
        CHECK(cycle_min() == 120);
    }
    SECTION("a stop that ran") {
        REQUIRE(backend.dryers.stop_drying().success());
        backend.ran(1);
        CHECK(cycle_min() == 0);
    }
    SECTION("a stop answered after the start that followed it") {
        REQUIRE(backend.dryers.stop_drying().success());
        REQUIRE(backend.dryers.start_drying(50.0f, 200).success());
        backend.ran(2);
        backend.ran(1);
        CHECK(cycle_min() == 200);
    }
    SECTION("a refused start leaves the running cycle's length") {
        REQUIRE(backend.dryers.start_drying(50.0f, 200).success());
        backend.failed(1, error(Error::JSON_RPC_ERROR, "no"));
        CHECK(cycle_min() == 120);
    }
    SECTION("a start with no temperature is refused, and is not a stop") {
        CHECK_FALSE(backend.dryers.start_drying(0.0f, 60).success());
        CHECK(backend.sent.size() == 1);
    }
}
