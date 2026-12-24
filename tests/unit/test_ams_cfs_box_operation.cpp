// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The step bar of a CFS box whose module publishes `operation`.
//
// The frames follow the plans box_change.py builds (_change_plan, _unload_plan,
// prepare_resume): a swap is heat, cut, unload, load, heat, purge; a cold bay load
// is load, heat, purge (it heats while the CFS feeds); an unload is heat, cut,
// unload; a runout is unload, load, purge, return; a resume is heat, purge,
// temperature. Operation.step() inserts a step it did not plan right after the
// active one and skips pending steps it passes over (never the active one), and
// status() leaves skipped steps out, so the list changes while the command runs.

#include "ui_ams_sidebar.h"
#include "ui_step_progress.h"

#include "../test_fixtures.h"
#include "../test_helpers/widget_in_tree.h"
#include "ams_backend_cfs.h"
#include "ams_state.h"
#include "ams_step_model.h"
#include "cfs_status_parse.h"
#include "core/update_queue.h"
#include "test_helpers/ams_sidebar_xml.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/cfs_test_access.h"
#include "test_helpers/log_capture.h"
#include "test_helpers/notice_capture.h"
#include "test_helpers/registered_backend.h"

#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using namespace helix::printer;

namespace {

using StepList = std::vector<std::pair<std::string, std::string>>;

/// One `operation` object as printer.box.operation reports it.
json operation(const std::string& kind, const std::string& state, const StepList& steps) {
    json list = json::array();
    for (const auto& [name, step_state] : steps) {
        list.push_back({{"name", name},
                        {"state", step_state},
                        {"done_mm", nullptr},
                        {"total_mm", nullptr},
                        {"estimated", false},
                        {"temperature", nullptr}});
    }
    return {{"kind", kind}, {"state", state},         {"source", nullptr},
            {"target", 1},  {"source_tool", nullptr}, {"target_tool", nullptr},
            {"elapsed", 0}, {"message", nullptr},     {"steps", list}};
}

/// A swap's plan with the step at @p active running and every earlier one done.
json swap_at(size_t active) {
    static const std::vector<std::string> plan = {"heat", "cut", "unload", "load", "heat", "purge"};
    StepList steps;
    for (size_t i = 0; i < plan.size(); ++i) {
        steps.emplace_back(plan[i], i < active ? "done" : i == active ? "active" : "pending");
    }
    return operation("change", "running", steps);
}

json box_frame(const json& box) {
    return json{{"box", box}};
}

json operation_frame(const json& op) {
    return box_frame(json{{"operation", op}});
}

json load_fork_box() {
    const std::string src = __FILE__;
    const auto pos = src.rfind("tests/unit/");
    const std::string path = src.substr(0, pos) + "tests/fixtures/cfs_fork_four_box_L8MMBCCK.json";
    std::ifstream f(path);
    INFO("fixture missing: " << path);
    REQUIRE(f.is_open());
    json j;
    f >> j;
    return j;
}

class OperationCfs : public AmsBackendCfs {
  public:
    using AmsBackendCfs::AmsBackendCfs;
    AmsError execute_gcode(const std::string& /*gcode*/) override {
        return AmsErrorHelper::success();
    }
    /// The script the app sends; it ends when the test calls complete_action().
    AmsError dispatch_action_script(std::string gcode) override {
        dispatched.push_back(std::move(gcode));
        return AmsErrorHelper::success();
    }
    std::vector<std::string> dispatched;
};

struct OperationFixture : public XMLTestFixture {
    OperationFixture() {
        CfsTestAccess::answer_unit_registration(*backend_reg, json::object());
        AmsState::instance().init_subjects(true);
        feed(box_frame(load_fork_box()));
    }

    ~OperationFixture() override {
        sidebar_.reset();
        if (panel_ && helix::test::widget_in_tree(panel_)) {
            lv_obj_delete(panel_);
        }
        helix::ui::UpdateQueue::instance().drain();
    }

    void feed(const json& params) {
        json notification;
        notification["params"] = json::array({params, 0.0});
        backend().fire_status(notification);
        helix::ui::UpdateQueue::instance().drain();
        helix::ui::UpdateQueue::instance().drain();
    }

    void feed_operation(const json& op) {
        feed(operation_frame(op));
    }

    helix::test::WiredBackend<OperationCfs>& backend() {
        return *backend_reg;
    }

    [[nodiscard]] IStepOperation* steps() {
        return backend().as<IStepOperation>();
    }

    [[nodiscard]] std::vector<std::string> model_labels() {
        std::vector<std::string> out;
        for (const auto& s :
             steps()->get_operation_step_model(StepOperationType::LOAD_SWAP).steps) {
            out.push_back(s.label);
        }
        return out;
    }

    [[nodiscard]] AmsAction published_action() {
        return backend().get_system_info().action;
    }

    [[nodiscard]] int phase() {
        return lv_subject_get_int(AmsState::instance().get_ams_operation_phase_subject());
    }

    void open_sidebar() {
        helix::test::register_ams_sidebar_xml();
        panel_ = lv_obj_create(test_screen());
        const char* attrs[] = {"name", "ams_operation_sidebar", nullptr};
        REQUIRE(lv_xml_create(panel_, "ams_sidebar", attrs) != nullptr);
        sidebar_ = std::make_unique<helix::ui::AmsOperationSidebar>(state());
        REQUIRE(sidebar_->setup(panel_));
        sidebar_->init_observers();
        helix::ui::UpdateQueue::instance().drain();
    }

    [[nodiscard]] lv_obj_t* bar() const {
        lv_obj_t* container = lv_obj_find_by_name(panel_, "progress_stepper_container");
        REQUIRE(container != nullptr);
        REQUIRE(lv_obj_get_child_count(container) > 0);
        return lv_obj_get_child(container, 0);
    }

    [[nodiscard]] std::vector<std::string> bar_labels() const {
        std::vector<std::string> out;
        lv_obj_t* b = bar();
        for (uint32_t i = 0; i < lv_obj_get_child_count(b); ++i) {
            lv_obj_t* item = lv_obj_get_child(b, static_cast<int32_t>(i));
            if (lv_obj_t* label = lv_obj_find_by_name(item, "step_label")) {
                out.emplace_back(lv_label_get_text(label));
            }
        }
        return out;
    }

    /// The step the bar marks Active, -1 when none.
    [[nodiscard]] int bar_active() const {
        lv_obj_t* b = bar();
        for (int i = 0; i < static_cast<int>(bar_labels().size()); ++i) {
            if (ui_step_progress_test_get_state(b, i) == StepState::Active) {
                return i;
            }
        }
        return -1;
    }

    /// The box reports bay @p slot loaded with filament at the toolhead (-1: none).
    void report_loaded(int slot) {
        feed(box_frame(json{{"loaded_slot", slot}, {"filament_detected", slot >= 0}}));
    }

    [[nodiscard]] int current_slot() {
        return backend().get_system_info().current_slot;
    }

    /// The AMS status line as the panel shows it.
    [[nodiscard]] std::string status_line() {
        return lv_subject_get_string(AmsState::instance().get_ams_action_detail_subject());
    }

    helix::test::RegisteredWired<OperationCfs> backend_reg;
    std::unique_ptr<helix::ui::AmsOperationSidebar> sidebar_;
    lv_obj_t* panel_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(OperationFixture, "A box that never publishes operation keeps the coarse bar",
                 "[ams][cfs][operation]") {
    CHECK(steps() == nullptr);
    CHECK(published_action() == AmsAction::IDLE);

    // The phase synth still owns the action there.
    CfsTestAccess::set_filament_sensor(backend(), true, true);
    CfsTestAccess::force_phase_intent(backend(), AmsAction::LOADING);
    feed(json{{"filament_switch_sensor filament_sensor", json{{"filament_detected", false}}}});
    // The switch dropped: the cut is done and the old filament is on its way out.
    CHECK(published_action() == AmsAction::UNLOADING);
}

TEST_CASE_METHOD(OperationFixture, "An explicit null operation is the capability with no command",
                 "[ams][cfs][operation]") {
    feed(box_frame(json{{"operation", nullptr}}));

    REQUIRE(steps() != nullptr);
    CHECK(model_labels().empty());
    CHECK_FALSE(steps()->running_step_operation().has_value());
    CHECK(published_action() == AmsAction::IDLE);
    CHECK(phase() == -1);
}

TEST_CASE_METHOD(OperationFixture, "A frame without the operation key leaves the operation alone",
                 "[ams][cfs][operation]") {
    feed_operation(swap_at(1));
    REQUIRE(phase() == 1);

    feed(box_frame(json{{"temp_c", 31}}));

    CHECK(phase() == 1);
    CHECK(model_labels().size() == 6);
    CHECK(published_action() == AmsAction::CUTTING);
}

TEST_CASE_METHOD(OperationFixture, "Each kind names the operation the sidebar follows",
                 "[ams][cfs][operation]") {
    const std::vector<std::pair<std::string, StepOperationType>> kinds = {
        {"load", StepOperationType::LOAD_FRESH},  {"resume", StepOperationType::LOAD_FRESH},
        {"change", StepOperationType::LOAD_SWAP}, {"runout", StepOperationType::LOAD_SWAP},
        {"unload", StepOperationType::UNLOAD},
    };
    for (const auto& [kind, op] : kinds) {
        INFO(kind);
        feed_operation(operation(kind, "running", {{"heat", "active"}}));
        CHECK(steps()->running_step_operation() == op);
    }
    feed_operation(operation("calibrate", "running", {{"heat", "active"}}));
    CHECK_FALSE(steps()->running_step_operation().has_value());

    // The return step reads as the operation's direction.
    feed_operation(operation("change", "running", {{"load", "done"}, {"return", "active"}}));
    CHECK(published_action() == AmsAction::LOADING);
    feed_operation(operation("unload", "running", {{"unload", "done"}, {"return", "active"}}));
    CHECK(published_action() == AmsAction::UNLOADING);
}

TEST_CASE_METHOD(OperationFixture, "A stock unit frame takes the capability away",
                 "[ams][cfs][operation]") {
    feed_operation(swap_at(2));
    REQUIRE(steps() != nullptr);

    feed(box_frame(json{{"state", "connect"},
                        {"filament", 1},
                        {"auto_refill", 1},
                        {"filament_useup", 0},
                        {"map", json{{"T1A", "T1A"}}},
                        {"T1", json{{"state", "connect"},
                                    {"filament", "None"},
                                    {"vender", json::array({"Creality", "none", "none", "none"})},
                                    {"material_type", json::array({"-1", "-1", "-1", "-1"})},
                                    {"color_value", json::array({"-1", "-1", "-1", "-1"})},
                                    {"remain_len", json::array({100, 100, 100, 100})}}}}));

    CHECK(steps() == nullptr);
    CHECK(published_action() == AmsAction::IDLE);
    CHECK(phase() == -1);
}

TEST_CASE_METHOD(OperationFixture,
                 "The sidebar keeps its bar while the list holds and rebuilds when it changes",
                 "[ams][cfs][operation][sidebar]") {
    open_sidebar();
    // A bay -> bay change whose new filament needs no hotter purge.
    feed_operation(operation("change", "running",
                             {{"heat", "active"},
                              {"cut", "pending"},
                              {"unload", "pending"},
                              {"load", "pending"},
                              {"purge", "pending"}}));
    REQUIRE(bar_labels().size() == 5);
    lv_obj_t* const first = bar();

    feed_operation(operation("change", "running",
                             {{"heat", "done"},
                              {"cut", "active"},
                              {"unload", "pending"},
                              {"load", "pending"},
                              {"purge", "pending"}}));
    CHECK(bar() == first);
    CHECK(bar_active() == 1);

    // The nozzle cooled during the feed: heat inserted after the load.
    feed_operation(operation("change", "running",
                             {{"heat", "done"},
                              {"cut", "done"},
                              {"unload", "done"},
                              {"load", "done"},
                              {"heat", "active"},
                              {"purge", "pending"}}));
    REQUIRE(bar_labels().size() == 6);
    CHECK(bar_active() == 4);
    // The steps already finished read as finished on the new bar.
    for (int i = 0; i < 4; ++i) {
        INFO("step " << i);
        CHECK(ui_step_progress_test_get_state(bar(), i) == StepState::Completed);
    }
}

TEST_CASE_METHOD(OperationFixture, "A sidebar opened mid-run draws the running command's steps",
                 "[ams][cfs][operation][sidebar]") {
    feed_operation(swap_at(2));
    open_sidebar();

    REQUIRE(bar_labels().size() == 6);
    CHECK(bar_active() == 2);
    CHECK(AmsState::instance().get_active_step_operation() == StepOperationType::LOAD_SWAP);
}

TEST_CASE_METHOD(OperationFixture,
                 "The sidebar keeps its bar when the command stops or its list empties",
                 "[ams][cfs][operation][sidebar]") {
    open_sidebar();
    feed_operation(swap_at(3));
    lv_obj_t* shown = bar();
    REQUIRE(bar_labels().size() == 6);

    json stopped = swap_at(3);
    stopped["state"] = "waiting";
    feed_operation(stopped);
    CHECK(bar() == shown);
    CHECK(bar_labels().size() == 6);

    feed_operation(swap_at(5));
    shown = bar();
    REQUIRE(bar_labels().size() == 6);
    feed(box_frame(json{{"operation", nullptr}}));

    // Not the coarse three-step bar for the moment before the action goes idle.
    CHECK(bar() == shown);
    CHECK(bar_labels().size() == 6);
}

TEST_CASE_METHOD(OperationFixture, "A change clears the old slot after its unload",
                 "[ams][cfs][operation]") {
    report_loaded(0);
    REQUIRE(current_slot() == 0);

    SECTION("one the app did not start") {
        // A print's or macro's command, at its load: the unload is done.
        feed_operation(swap_at(3));
    }
    SECTION("one the app dispatched follows the module's kind") {
        REQUIRE(backend().load_filament(1).success());
        REQUIRE(CfsTestAccess::phase_active(backend()));
        // No step is active yet, so the raw action shows. The dispatch-time
        // synth wrote CUTTING (filament at the toolhead); the module says this
        // is a change (bay -> bay with the head switch clear: unload, load).
        feed_operation(
            operation("change", "running", {{"unload", "pending"}, {"load", "pending"}}));
    }
    report_loaded(-1);

    CHECK(current_slot() == -1);
    CHECK(published_action() == AmsAction::LOADING);
}

TEST_CASE_METHOD(OperationFixture,
                 "An unload the app dispatched reads UNLOADING while the module runs it",
                 "[ams][cfs][operation]") {
    report_loaded(0);
    REQUIRE(backend().unload_filament(0).success());

    // The head switch reads clear: the plan is the unload alone, with no heat.
    feed_operation(operation("unload", "running", {{"unload", "pending"}}));
    CHECK(published_action() == AmsAction::UNLOADING);

    // The command's end frame arrives before the script's answer.
    feed(box_frame(json{{"operation", nullptr}}));
    CHECK(published_action() == AmsAction::UNLOADING);
    CfsTestAccess::complete_action(backend());
    CHECK(published_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(OperationFixture,
                 "A fresh load the app dispatched keeps its slot until the box names it",
                 "[ams][cfs][operation]") {
    REQUIRE(backend().load_filament(1).success());
    REQUIRE(current_slot() == 1);

    feed_operation(operation("load", "running", {{"heat", "active"}, {"load", "pending"}}));
    report_loaded(-1);

    CHECK(current_slot() == 1);
}

TEST_CASE_METHOD(OperationFixture, "A stopped command the app dispatched ends with its script",
                 "[ams][cfs][operation]") {
    report_loaded(0);
    REQUIRE(backend().unload_filament(0).success());
    feed_operation(operation("unload", "running", {{"heat", "done"}, {"cut", "active"}}));
    CHECK_FALSE(backend().get_system_info().operation_stopped);

    // The script is still running: the action is its own to settle.
    feed_operation(operation("unload", "failed", {{"heat", "done"}, {"cut", "active"}}));
    CHECK(backend().get_system_info().operation_stopped);
    CHECK(published_action() != AmsAction::IDLE);

    // A retry starts clean.
    CfsTestAccess::complete_action(backend());
    feed_operation(operation("unload", "running", {{"heat", "active"}, {"cut", "pending"}}));
    CHECK_FALSE(backend().get_system_info().operation_stopped);
}

TEST_CASE_METHOD(OperationFixture, "A Klipper restart or a backend start forgets the command",
                 "[ams][cfs][operation]") {
    feed_operation(swap_at(2));
    REQUIRE(steps() != nullptr);

    SECTION("a Klipper restart mid-run") {
        CfsTestAccess::klipper_restarted(backend());
        helix::ui::UpdateQueue::instance().drain();
        CHECK(steps() == nullptr);
        CHECK(published_action() == AmsAction::IDLE);
        CHECK(phase() == -1);

        // The restarted module's snapshot names a command already running.
        feed_operation(swap_at(4));
        CHECK(published_action() == AmsAction::HEATING);
        CHECK(steps()->running_step_operation() == StepOperationType::LOAD_SWAP);
    }
    SECTION("a backend start") {
        CfsTestAccess::call_on_started(backend());
        CHECK(steps() == nullptr);
        CHECK(published_action() == AmsAction::IDLE);
    }
}

// Stopped in a print (_stop_for_user / _operation_failed -> _op_stop): the module
// keeps the command with state waiting or failed and message =
// recovery_instruction(), "<reason>. <action>", and pauses the job.

TEST_CASE_METHOD(OperationFixture,
                 "A change stopped in a print puts the module's instruction on the status line",
                 "[ams][cfs][operation]") {
    // A print's External -> bay change: heat, cut, pull, load, purge, temperature,
    // return. _free_filament runs under cut; _op_step("pull") and the UserStep it
    // raises share one reactor slice, so the next frame is already the stop.
    feed_operation(operation("change", "running",
                             {{"heat", "done"},
                              {"cut", "active"},
                              {"pull", "pending"},
                              {"load", "pending"},
                              {"purge", "pending"},
                              {"temperature", "pending"},
                              {"return", "pending"}}));
    REQUIRE(published_action() != AmsAction::IDLE);

    json waiting = operation("change", "waiting",
                             {{"heat", "done"},
                              {"cut", "done"},
                              {"pull", "active"},
                              {"load", "pending"},
                              {"purge", "pending"},
                              {"temperature", "pending"},
                              {"return", "pending"}});
    waiting["message"] = "Box 1, slot 2 is next. Pull the External filament out, then resume.";
    // block_resume publishes the recovery in the same frame.
    feed(box_frame(json{{"operation", waiting},
                        {"recovery", json{{"blocked", true},
                                          {"automatic", true},
                                          {"target", 1},
                                          {"step", "attendance"},
                                          {"reason", "Box 1, slot 2 is next"}}}}));

    CHECK(published_action() == AmsAction::IDLE);
    CHECK(backend().get_system_info().operation_stopped);
    CHECK(status_line() == "Box 1, slot 2 is next. Pull the External filament out, then resume.");

    // RESUME: prepare_resume starts its own command, and the instruction is done.
    feed_operation(
        operation("resume", "running",
                  {{"heat", "active"}, {"purge", "pending"}, {"temperature", "pending"}}));
    CHECK(status_line() != waiting["message"].get<std::string>());

    // It also goes when the module drops the stopped command: the job ended or
    // its recovery was cleared.
    waiting["message"] = "The External spool is next. Insert the External filament, then resume.";
    feed_operation(waiting);
    REQUIRE(status_line() == waiting["message"].get<std::string>());
    feed(box_frame(json{{"operation", nullptr}}));
    CHECK(status_line() != waiting["message"].get<std::string>());
    CHECK(backend().get_system_info().operation_detail.empty());
}

TEST_CASE_METHOD(
    OperationFixture,
    "A load the app dispatched that the module stopped is neither a fault nor a success",
    "[ams][cfs][operation]") {
    // External with nothing inserted, in a print: insert is its first step, and
    // activating it raises the stop in the same slice, so no running frame shows it.
    CfsTestAccess::set_filament_sensor(backend(), true, false);
    CfsTestAccess::force_phase_intent(backend(), AmsAction::LOADING);
    feed_operation(operation("change", "running",
                             {{"insert", "pending"}, {"load", "pending"}, {"purge", "pending"}}));
    json waiting = operation("change", "waiting",
                             {{"insert", "active"}, {"load", "pending"}, {"purge", "pending"}});
    waiting["message"] = "The External spool is next. Insert the External filament, then resume.";
    feed_operation(waiting);

    // The script returns without an error; the toolhead switch still reads empty.
    CfsTestAccess::complete_action(backend());

    CHECK(published_action() == AmsAction::IDLE);
    CHECK(backend().get_system_info().operation_stopped);
    CHECK(status_line() == waiting["message"].get<std::string>());
}

// Stopped outside a print (_stop_for_user, not print_context): the module ends the
// command (operation null) and only says "Pull the External filament out, then
// load <slot>." on the console. External -> bay is the one such stop: the change
// releases the External filament under its cut step, then activates pull and stops
// in the same slice, so the last running frame has cut active and pull pending.

namespace {

const StepList kExternalToBay = {{"heat", "pending"},
                                 {"cut", "pending"},
                                 {"pull", "pending"},
                                 {"load", "pending"},
                                 {"purge", "pending"}};

/// kExternalToBay with the steps before @p active done and that one running. The
/// module publishes it running up to the cut (1); at the pull (2) only stopped.
json external_to_bay_at(size_t active) {
    StepList steps = kExternalToBay;
    for (size_t i = 0; i < steps.size(); ++i) {
        steps[i].second = i < active ? "done" : i == active ? "active" : "pending";
    }
    return operation("change", "running", steps);
}

/// The instruction to pull the External filament out and load the slot again.
bool asks_pull_then_load(const std::string& text) {
    return text.rfind("Pull the External filament out by hand, then load ", 0) == 0;
}

struct ExternalPullFixture : OperationFixture {
    helix::test::ScopedNoticeCapture notices;

    void run_to_cut() {
        for (size_t i = 0; i <= 1; ++i) {
            feed_operation(external_to_bay_at(i));
        }
    }
};

} // namespace

TEST_CASE_METHOD(ExternalPullFixture,
                 "An External-to-bay change outside a print asks for the second tap",
                 "[ams][cfs][operation]") {
    // The released filament may still sit at the switch: a success, to the sensor.
    CfsTestAccess::set_filament_sensor(backend(), true, true);
    REQUIRE(backend().load_filament(1).success());
    feed_operation(operation("change", "running", kExternalToBay));
    run_to_cut();

    // The script answers before the frame that drops the command.
    CfsTestAccess::complete_action(backend());
    helix::ui::UpdateQueue::instance().drain();

    CHECK(published_action() == AmsAction::IDLE);
    CHECK(backend().get_system_info().operation_stopped);
    CHECK(asks_pull_then_load(status_line()));
    REQUIRE(notices.all().size() == 1);
    CHECK(asks_pull_then_load(notices.all()[0].message));

    // The null frame that follows says nothing new.
    feed(box_frame(json{{"operation", nullptr}}));
    CHECK(notices.all().size() == 1);
    CHECK(asks_pull_then_load(status_line()));

    // The second tap starts the next command, and the instruction is done.
    feed_operation(operation("change", "running", {{"load", "active"}, {"purge", "pending"}}));
    CHECK_FALSE(asks_pull_then_load(status_line()));
}

TEST_CASE_METHOD(ExternalPullFixture,
                 "A console External-to-bay change is a pull stop unless it failed first",
                 "[ams][cfs][operation]") {
    const bool failed = GENERATE(false, true);
    CAPTURE(failed);
    run_to_cut();
    if (failed) {
        // _operation_failed outside a print: _op_end, then the gcode error.
        (void)backend().classify_error("!! [BOX]: External spool cut failed: Cut sensor is not "
                                       "in standby. Heater off.",
                                       helix::ClassifyContext{});
    }
    feed(box_frame(json{{"operation", nullptr}}));
    helix::ui::UpdateQueue::instance().drain();

    CHECK(published_action() == AmsAction::IDLE);
    CHECK(backend().get_system_info().operation_stopped);
    CHECK(asks_pull_then_load(status_line()) == !failed);
    CHECK(notices.all().size() == (failed ? 0 : 1));
}

TEST_CASE_METHOD(ExternalPullFixture,
                 "In a print the pull stop leaves the instruction to the module",
                 "[ams][cfs][operation]") {
    CfsTestAccess::set_print_lifecycle(backend(), PrintState::Paused);
    CfsTestAccess::set_filament_sensor(backend(), true, true);
    REQUIRE(backend().load_filament(1).success());
    run_to_cut();
    CfsTestAccess::complete_action(backend());
    helix::ui::UpdateQueue::instance().drain();

    CHECK(published_action() == AmsAction::IDLE);
    CHECK(backend().get_system_info().operation_stopped);
    CHECK(notices.all().empty());

    json waiting = external_to_bay_at(2);
    waiting["state"] = "waiting";
    waiting["message"] = "Box 1, slot 2 is next. Pull the External filament out, then resume.";
    feed_operation(waiting);
    CHECK(status_line() == waiting["message"].get<std::string>());
}

TEST_CASE_METHOD(OperationFixture, "A console unload that fails outside a print is not a success",
                 "[ams][cfs][operation]") {
    feed_operation(operation("unload", "running",
                             {{"heat", "active"}, {"cut", "pending"}, {"unload", "pending"}}));
    // unload() outside a print: _op_end, then the gcode error.
    (void)backend().classify_error(
        "!! [BOX]: Unload failed: CFS did not respond during unload. Heater off.",
        helix::ClassifyContext{});
    feed(box_frame(json{{"operation", nullptr}}));

    CHECK(published_action() == AmsAction::IDLE);
    CHECK(backend().get_system_info().operation_stopped);

    // A warning while the unload goes on (_cutter_ready) is no failure.
    feed_operation(operation("unload", "running",
                             {{"heat", "active"}, {"cut", "pending"}, {"unload", "pending"}}));
    (void)backend().classify_error(
        "!! [BOX]: Skipping cutting because cutter is not calibrated; run CALIBRATE_CUT_POS",
        helix::ClassifyContext{});
    feed_operation(operation("unload", "running", {{"heat", "done"}, {"unload", "active"}}));
    feed(box_frame(json{{"operation", nullptr}}));
    CHECK_FALSE(backend().get_system_info().operation_stopped);

    // The next console unload that simply finishes is a success again.
    feed_operation(operation("unload", "running", {{"unload", "active"}}));
    feed(box_frame(json{{"operation", nullptr}}));
    CHECK_FALSE(backend().get_system_info().operation_stopped);
}

// The pull step (_unload_external): the extruder is released and the module waits,
// with no time limit, for the toolhead switch to clear. Only the user moves.

TEST_CASE_METHOD(OperationFixture, "The pull step asks the user to pull the filament out by hand",
                 "[ams][cfs][operation]") {
    // An External unload: heat, cut, pull.
    feed_operation(
        operation("unload", "running", {{"heat", "done"}, {"cut", "active"}, {"pull", "pending"}}));
    CHECK(status_line() != "Pull the filament out by hand");

    feed_operation(
        operation("unload", "running", {{"heat", "done"}, {"cut", "done"}, {"pull", "active"}}));
    CHECK(model_labels()[2] == "Pull out by hand");
    CHECK(status_line() == "Pull the filament out by hand");

    // The switch cleared and the module finished.
    feed(box_frame(json{{"operation", nullptr}}));
    CHECK(status_line() != "Pull the filament out by hand");
    CHECK(backend().get_system_info().operation_detail.empty());
}

// The temperature step (_wait_for_final_temperature): the purge ran at the hotter
// of the two filaments' temperatures, and this step waits for the print's own,
// forcing the part fan on when the nozzle is hotter than that.

namespace {

/// A print's bay -> bay change at its temperature step, which states @p target_c.
json change_at_temperature(double target_c) {
    json op = operation("change", "running",
                        {{"heat", "done"},
                         {"cut", "done"},
                         {"unload", "done"},
                         {"load", "done"},
                         {"purge", "done"},
                         {"temperature", "active"},
                         {"return", "pending"}});
    op["steps"][5]["temperature"] = target_c;
    return op;
}

} // namespace

TEST_CASE_METHOD(OperationFixture,
                 "The temperature step is a heat-up or a cool-down as it was entered",
                 "[ams][cfs][operation]") {
    struct Row {
        const char* name;
        double nozzle;
        double nozzle_target;
        double step_target;
        double later; // the nozzle while the step runs on
        bool heats;
    };
    for (const Row& row : {
             Row{"cools, and stays a cool-down once there", 240, 240, 220, 221, false},
             Row{"heats", 200, 210, 220, 220, true},
             // RESUME after a stop in a print, where the stop set M104 S140.
             Row{"a heat-up that overshoots stays one", 140, 140, 215, 219, true},
         }) {
        INFO(row.name);
        const char* label = row.heats ? "Heat nozzle" : "Cool nozzle";
        const auto revision = [] {
            return AmsState::instance().system_info()->operation_steps_revision;
        };
        feed(box_frame(json{{"operation", nullptr}}));
        feed(json{{"extruder", {{"temperature", row.nozzle}, {"target", row.nozzle_target}}}});
        feed_operation(operation("change", "running",
                                 {{"heat", "done"},
                                  {"cut", "done"},
                                  {"unload", "done"},
                                  {"load", "done"},
                                  {"purge", "active"},
                                  {"temperature", "pending"},
                                  {"return", "pending"}}));
        REQUIRE(model_labels()[5] == "Heat nozzle");
        const int planned = revision();

        json op = change_at_temperature(row.step_target);
        feed_operation(op);
        CHECK(model_labels()[5] == label);
        CHECK((published_action() == AmsAction::HEATING) == row.heats);
        // The bar rebuilds only to show a new label.
        CHECK((revision() == planned) == row.heats);
        const int entered = revision();

        // elapsed ticks, so the same frame comes again every second of the wait.
        feed(json{{"extruder", {{"temperature", row.later}}}});
        op["elapsed"] = 30;
        feed_operation(op);
        CHECK(model_labels()[5] == label);
        CHECK(revision() == entered);

        // The next change, with no null frame between, starts from a heat step.
        feed_operation(operation("change", "running",
                                 {{"heat", "active"},
                                  {"cut", "pending"},
                                  {"unload", "pending"},
                                  {"load", "pending"},
                                  {"purge", "pending"},
                                  {"temperature", "pending"},
                                  {"return", "pending"}}));
        CHECK(model_labels()[5] == "Heat nozzle");
    }
}

// A runout (change() with kind runout): unload, load, purge, return. A tail is
// purged out through the nozzle at the unload step (_eject_tail), which heats and
// steps unload again: on a cold nozzle heat goes in after the first unload and a
// second unload after it.

TEST_CASE_METHOD(OperationFixture, "A runout walks its plan, with the inserted heat and unload",
                 "[ams][cfs][operation]") {
    feed_operation(operation(
        "runout", "running",
        {{"unload", "active"}, {"load", "pending"}, {"purge", "pending"}, {"return", "pending"}}));
    CHECK(steps()->running_step_operation() == StepOperationType::LOAD_SWAP);
    CHECK(model_labels() ==
          std::vector<std::string>{"Unload filament", "Feed filament", "Purge", "Resume"});
    CHECK(published_action() == AmsAction::UNLOADING);

    feed_operation(operation("runout", "running",
                             {{"unload", "done"},
                              {"heat", "done"},
                              {"unload", "active"},
                              {"load", "pending"},
                              {"purge", "pending"},
                              {"return", "pending"}}));
    CHECK(model_labels().size() == 6);
    CHECK(phase() == 2);
    CHECK(published_action() == AmsAction::UNLOADING);
}

// A pause the user answers from the AMS panel: "Load a slot, then resume." The
// earlier command's waiting frame stays on show, resent every second, until the
// app's own command publishes or stops.

namespace {

json stale_waiting(int elapsed) {
    json waiting = operation("change", "waiting", {{"heat", "done"}, {"load", "active"}});
    waiting["message"] = "Box 1, slot 2 load failed: CFS did not respond during load. Load a "
                         "slot, then resume.";
    waiting["elapsed"] = elapsed;
    return waiting;
}

} // namespace

TEST_CASE_METHOD(OperationFixture, "Only a new stop settles the app's dispatched command",
                 "[ams][cfs][operation]") {
    // The load finishes inside one reactor slice with no frame of its own: the
    // old stop is resent before the script answers. A stop of its own, with no
    // running frame seen, restarts elapsed.
    const bool its_own = GENERATE(false, true);
    CAPTURE(its_own);
    feed_operation(stale_waiting(40));
    CfsTestAccess::set_filament_sensor(backend(), true, !its_own);
    CfsTestAccess::force_phase_intent(backend(), AmsAction::LOADING);

    feed_operation(stale_waiting(its_own ? 0 : 41));
    CfsTestAccess::complete_action(backend());

    CHECK(published_action() == AmsAction::IDLE);
    CHECK(backend().get_system_info().operation_stopped == its_own);
}
