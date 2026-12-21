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

TEST_CASE("CFS operation parse reads kind, state, known steps and the active one",
          "[ams][cfs][status_parse][operation]") {
    const auto parsed = cfs::parse_box_operation(swap_at(3));
    REQUIRE(parsed.has_value());
    CHECK(parsed->kind == cfs::BoxOperationKind::Change);
    CHECK(parsed->running);
    CHECK(parsed->steps ==
          std::vector<cfs::BoxStepName>{cfs::BoxStepName::Heat, cfs::BoxStepName::Cut,
                                        cfs::BoxStepName::Unload, cfs::BoxStepName::Load,
                                        cfs::BoxStepName::Heat, cfs::BoxStepName::Purge});
    CHECK(parsed->active_index == 3);

    const auto stopped = cfs::parse_box_operation(operation("unload", "waiting", {}));
    REQUIRE(stopped.has_value());
    CHECK(stopped->kind == cfs::BoxOperationKind::Unload);
    CHECK_FALSE(stopped->running);
}

TEST_CASE("CFS operation parse: null and non-objects are no operation",
          "[ams][cfs][status_parse][operation]") {
    CHECK_FALSE(cfs::parse_box_operation(json(nullptr)).has_value());
    CHECK_FALSE(cfs::parse_box_operation(json::array()).has_value());
    CHECK_FALSE(cfs::parse_box_operation(json("running")).has_value());
}

TEST_CASE("CFS operation parse: an unknown step is dropped and the others keep their order",
          "[ams][cfs][status_parse][operation]") {
    const auto parsed = cfs::parse_box_operation(operation(
        "load", "running",
        {{"heat", "done"}, {"wipe", "active"}, {"load", "pending"}, {"purge", "pending"}}));
    REQUIRE(parsed.has_value());
    CHECK(parsed->steps == std::vector<cfs::BoxStepName>{cfs::BoxStepName::Heat,
                                                         cfs::BoxStepName::Load,
                                                         cfs::BoxStepName::Purge});
    CHECK(parsed->unknown_steps == std::vector<std::string>{"wipe"});
    // The active step is one the parse cannot name, so no known step is active.
    CHECK(parsed->active_index == -1);
}

TEST_CASE("CFS operation parse: an unknown kind is kept as unknown",
          "[ams][cfs][status_parse][operation]") {
    const auto parsed = cfs::parse_box_operation(operation("calibrate", "running", {}));
    REQUIRE(parsed.has_value());
    CHECK(parsed->kind == cfs::BoxOperationKind::Unknown);
}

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

TEST_CASE_METHOD(OperationFixture,
                 "A swap the app did not start walks heat, cut, unload, load, heat, purge",
                 "[ams][cfs][operation]") {
    feed_operation(operation("change", "running",
                             {{"heat", "pending"},
                              {"cut", "pending"},
                              {"unload", "pending"},
                              {"load", "pending"},
                              {"heat", "pending"},
                              {"purge", "pending"}}));
    // Nothing active yet: the printer homes with the heater already on, so the
    // leading heat step is the current one.
    CHECK(steps()->running_step_operation() == StepOperationType::LOAD_SWAP);
    CHECK(phase() == 0);

    const std::vector<std::pair<AmsAction, std::string>> expected = {
        {AmsAction::HEATING, "Heat nozzle"},       {AmsAction::CUTTING, "Cut filament"},
        {AmsAction::UNLOADING, "Unload filament"}, {AmsAction::LOADING, "Feed filament"},
        {AmsAction::HEATING, "Heat nozzle"},       {AmsAction::PURGING, "Purge"}};
    for (size_t i = 0; i < expected.size(); ++i) {
        INFO("step " << i);
        feed_operation(swap_at(i));
        CHECK(phase() == static_cast<int>(i));
        CHECK(published_action() == expected[i].first);
        CHECK(model_labels()[i] == expected[i].second);
        CHECK(steps()
                  ->get_operation_step_model(StepOperationType::LOAD_SWAP)
                  .action_at(static_cast<int>(i)) == expected[i].first);
    }
}

TEST_CASE_METHOD(OperationFixture,
                 "Heat steps, the post-purge wait included, show the live temperature",
                 "[ams][cfs][operation]") {
    // A print's bay -> bay change at its wait for the print temperature.
    feed_operation(operation("change", "running",
                             {{"heat", "done"},
                              {"cut", "done"},
                              {"unload", "done"},
                              {"load", "done"},
                              {"purge", "done"},
                              {"temperature", "active"},
                              {"return", "pending"}}));
    const auto model = steps()->get_operation_step_model(StepOperationType::LOAD_SWAP);
    REQUIRE(model.steps.size() == 7);
    CHECK(model.steps[0].live_temp);
    CHECK_FALSE(model.steps[3].live_temp);
    CHECK(model.steps[5].live_temp);
    CHECK(published_action() == AmsAction::HEATING);
}

TEST_CASE_METHOD(OperationFixture, "The return step reads as the operation's direction",
                 "[ams][cfs][operation]") {
    feed_operation(operation("change", "running", {{"load", "done"}, {"return", "active"}}));
    CHECK(published_action() == AmsAction::LOADING);

    feed_operation(operation("unload", "running", {{"unload", "done"}, {"return", "active"}}));
    CHECK(published_action() == AmsAction::UNLOADING);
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
}

TEST_CASE_METHOD(OperationFixture, "An unload plan is heat, cut, unload", "[ams][cfs][operation]") {
    feed_operation(operation("unload", "running",
                             {{"heat", "done"}, {"cut", "active"}, {"unload", "pending"}}));
    CHECK(model_labels() ==
          std::vector<std::string>{"Heat nozzle", "Cut filament", "Unload filament"});
    CHECK(phase() == 1);
    CHECK(published_action() == AmsAction::CUTTING);
}

TEST_CASE_METHOD(OperationFixture,
                 "A step inserted mid-run changes the list and keeps the index true",
                 "[ams][cfs][operation]") {
    // A bay load planned hot: load, purge.
    feed_operation(operation("load", "running", {{"load", "active"}, {"purge", "pending"}}));
    CHECK(model_labels().size() == 2);
    CHECK(phase() == 0);
    const int revision = AmsState::instance().system_info()->operation_steps_revision;

    // _prepare_filament found the nozzle short of the purge temperature after the
    // feed: step("heat") inserts it right after the active load.
    feed_operation(
        operation("load", "running", {{"load", "done"}, {"heat", "active"}, {"purge", "pending"}}));
    CHECK(model_labels() == std::vector<std::string>{"Feed filament", "Heat nozzle", "Purge"});
    CHECK(phase() == 1);
    CHECK(published_action() == AmsAction::HEATING);
    CHECK(AmsState::instance().system_info()->operation_steps_revision != revision);
}

TEST_CASE_METHOD(OperationFixture, "A skipped step leaves the list and the index follows",
                 "[ams][cfs][operation]") {
    feed_operation(operation("unload", "running",
                             {{"heat", "active"}, {"cut", "pending"}, {"unload", "pending"}}));
    REQUIRE(model_labels().size() == 3);

    // No cutter ready: cut is never activated, and step("unload") skips it.
    feed_operation(operation("unload", "running", {{"heat", "done"}, {"unload", "active"}}));
    CHECK(model_labels() == std::vector<std::string>{"Heat nozzle", "Unload filament"});
    CHECK(phase() == 1);
    CHECK(published_action() == AmsAction::UNLOADING);
}

TEST_CASE_METHOD(OperationFixture, "Advancing within one list does not move the revision",
                 "[ams][cfs][operation]") {
    feed_operation(swap_at(0));
    const int revision = AmsState::instance().system_info()->operation_steps_revision;
    for (size_t i = 1; i < 6; ++i) {
        feed_operation(swap_at(i));
    }
    CHECK(AmsState::instance().system_info()->operation_steps_revision == revision);
}

TEST_CASE_METHOD(OperationFixture, "A step the build does not know is left out of the bar",
                 "[ams][cfs][operation]") {
    feed_operation(
        operation("load", "running",
                  {{"heat", "done"}, {"wipe", "done"}, {"load", "active"}, {"purge", "pending"}}));
    CHECK(model_labels() == std::vector<std::string>{"Heat nozzle", "Feed filament", "Purge"});
    CHECK(phase() == 1);

    // While the unknown step itself is the active one no known step is current:
    // the index is none and the action is the command's direction.
    feed_operation(operation(
        "load", "running",
        {{"heat", "done"}, {"wipe", "active"}, {"load", "pending"}, {"purge", "pending"}}));
    CHECK(phase() == -1);
    CHECK(published_action() == AmsAction::LOADING);
    CHECK(model_labels() == std::vector<std::string>{"Heat nozzle", "Feed filament", "Purge"});
}

TEST_CASE_METHOD(OperationFixture, "A stopped command is not running and names no step",
                 "[ams][cfs][operation]") {
    feed_operation(swap_at(4));
    REQUIRE(published_action() == AmsAction::HEATING);

    json stopped = swap_at(4);
    stopped["state"] = "waiting";
    stopped["message"] = "Load a spool and resume.";
    feed_operation(stopped);

    CHECK_FALSE(steps()->running_step_operation().has_value());
    CHECK(phase() == -1);
    CHECK(published_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(OperationFixture, "The command ending returns the machine to idle",
                 "[ams][cfs][operation]") {
    feed_operation(swap_at(5));
    REQUIRE(published_action() == AmsAction::PURGING);

    feed(box_frame(json{{"operation", nullptr}}));

    CHECK(published_action() == AmsAction::IDLE);
    CHECK(phase() == -1);
    CHECK(model_labels().empty());
    CHECK_FALSE(steps()->running_step_operation().has_value());
}

TEST_CASE_METHOD(OperationFixture,
                 "A command this app dispatched follows the module, not the sensor edges",
                 "[ams][cfs][operation]") {
    CfsTestAccess::set_filament_sensor(backend(), true, true);
    CfsTestAccess::force_phase_intent(backend(), AmsAction::LOADING);
    feed_operation(swap_at(3)); // load
    REQUIRE(published_action() == AmsAction::LOADING);

    // The cut trips the toolhead switch. The synth would call that CUTTING.
    feed(json{{"filament_switch_sensor filament_sensor", json{{"filament_detected", false}}}});
    CHECK(published_action() == AmsAction::LOADING);

    // With the module's command over, the action is still the one dispatched:
    // the sensor edge did not rewrite it behind the step projection.
    feed(box_frame(json{{"operation", nullptr}}));
    CHECK(published_action() == AmsAction::LOADING);

    // The script's completion still settles the action and its verdict.
    feed(json{{"filament_switch_sensor filament_sensor", json{{"filament_detected", true}}}});
    CfsTestAccess::complete_action(backend());
    CHECK(published_action() == AmsAction::IDLE);
    CHECK_FALSE(CfsTestAccess::phase_active(backend()));
}

TEST_CASE_METHOD(OperationFixture, "The command ending leaves a dispatched action to its script",
                 "[ams][cfs][operation]") {
    CfsTestAccess::force_phase_intent(backend(), AmsAction::UNLOADING);
    feed_operation(operation("unload", "running", {{"unload", "active"}}));
    feed(box_frame(json{{"operation", nullptr}}));

    // Only the script's completion ends an operation the app dispatched.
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
                 "The sidebar draws the module's steps and follows the active one",
                 "[ams][cfs][operation][sidebar]") {
    open_sidebar();
    feed_operation(swap_at(0));

    REQUIRE(bar_labels().size() == 6);
    CHECK(bar_labels()[1] == "Cut filament");
    CHECK(bar_labels()[5] == "Purge");
    CHECK(bar_active() == 0);

    feed_operation(swap_at(3));
    CHECK(bar_active() == 3);
    CHECK(ui_step_progress_test_get_state(bar(), 1) == StepState::Completed);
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

TEST_CASE_METHOD(OperationFixture, "The sidebar keeps its bar when the command's list empties",
                 "[ams][cfs][operation][sidebar]") {
    open_sidebar();
    feed_operation(swap_at(5));
    REQUIRE(bar_labels().size() == 6);
    lv_obj_t* const shown = bar();

    feed(box_frame(json{{"operation", nullptr}}));

    // Not the coarse three-step bar for the moment before the action goes idle.
    CHECK(bar() == shown);
    CHECK(bar_labels().size() == 6);
}

// A print's or macro's command: the box reports "nothing loaded" after the unload,
// and the old bay must stop reading as current.
TEST_CASE_METHOD(OperationFixture,
                 "A change the app did not start clears the old slot after its unload",
                 "[ams][cfs][operation]") {
    report_loaded(0);
    REQUIRE(current_slot() == 0);

    feed_operation(swap_at(3)); // load: the unload is done
    report_loaded(-1);

    CHECK(current_slot() == -1);
    CHECK(published_action() == AmsAction::LOADING);
}

TEST_CASE_METHOD(OperationFixture,
                 "A change the app dispatched follows the module's kind and clears the slot too",
                 "[ams][cfs][operation]") {
    report_loaded(0);
    REQUIRE(current_slot() == 0);
    REQUIRE(backend().load_filament(1).success());
    REQUIRE(CfsTestAccess::phase_active(backend()));

    // No step is active yet, so the raw action shows. The dispatch-time synth
    // wrote CUTTING (filament at the toolhead); the module says this is a change
    // (bay -> bay with the head switch clear: unload, load).
    feed_operation(operation("change", "running", {{"unload", "pending"}, {"load", "pending"}}));
    CHECK(published_action() == AmsAction::LOADING);

    report_loaded(-1);
    CHECK(current_slot() == -1);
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

TEST_CASE_METHOD(OperationFixture, "A command that stopped or failed is not a success to report",
                 "[ams][cfs][operation]") {
    feed_operation(swap_at(2));
    CHECK_FALSE(backend().get_system_info().operation_stopped);

    json failed = swap_at(2);
    failed["state"] = "failed";
    feed_operation(failed);
    CHECK(published_action() == AmsAction::IDLE);
    CHECK(backend().get_system_info().operation_stopped);

    // The next command clears it, and so does a command that simply ends.
    feed_operation(swap_at(0));
    CHECK_FALSE(backend().get_system_info().operation_stopped);
    feed(box_frame(json{{"operation", nullptr}}));
    CHECK_FALSE(backend().get_system_info().operation_stopped);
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

TEST_CASE_METHOD(OperationFixture, "A stopped command offers no step list, a resumed one does",
                 "[ams][cfs][operation]") {
    json stopped = swap_at(2);
    stopped["state"] = "waiting";
    feed_operation(stopped);
    CHECK(model_labels().empty());

    feed_operation(swap_at(2));
    CHECK(model_labels().size() == 6);
}

TEST_CASE_METHOD(OperationFixture, "A Klipper restart mid-run forgets the command",
                 "[ams][cfs][operation]") {
    feed_operation(swap_at(2));
    REQUIRE(steps() != nullptr);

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

TEST_CASE_METHOD(OperationFixture, "A backend start forgets the last session's command",
                 "[ams][cfs][operation]") {
    feed_operation(swap_at(2));
    REQUIRE(steps() != nullptr);

    CfsTestAccess::call_on_started(backend());

    CHECK(steps() == nullptr);
    CHECK(published_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(OperationFixture,
                 "A command borrows the action again whatever an earlier run left",
                 "[ams][cfs][operation]") {
    feed_operation(swap_at(1)); // borrows
    // The app's own dispatch takes over mid-run and its script ends first.
    CfsTestAccess::force_phase_intent(backend(), AmsAction::LOADING);
    CfsTestAccess::complete_action(backend());
    REQUIRE(published_action() == AmsAction::IDLE);

    feed_operation(swap_at(2));
    CHECK(published_action() == AmsAction::UNLOADING);
}

TEST_CASE_METHOD(OperationFixture, "A second identical run opens on a fresh bar",
                 "[ams][cfs][operation][sidebar]") {
    open_sidebar();
    feed_operation(swap_at(5));
    REQUIRE(bar_active() == 5);
    feed(box_frame(json{{"operation", nullptr}}));

    StepList pending;
    for (const char* name : {"heat", "cut", "unload", "load", "heat", "purge"}) {
        pending.emplace_back(name, "pending");
    }
    feed_operation(operation("change", "running", pending));

    REQUIRE(bar_labels().size() == 6);
    // The leading heat runs while the printer homes; nothing reads finished.
    CHECK(ui_step_progress_test_get_state(bar(), 0) == StepState::Active);
    for (int i = 1; i < 6; ++i) {
        INFO("step " << i);
        CHECK(ui_step_progress_test_get_state(bar(), i) == StepState::Pending);
    }
}

TEST_CASE_METHOD(OperationFixture, "A command that stops leaves the step bar as it was",
                 "[ams][cfs][operation][sidebar]") {
    open_sidebar();
    feed_operation(swap_at(3));
    lv_obj_t* const shown = bar();
    REQUIRE(bar_labels().size() == 6);

    json stopped = swap_at(3);
    stopped["state"] = "waiting";
    feed_operation(stopped);

    CHECK(bar() == shown);
    CHECK(bar_labels().size() == 6);
}

TEST_CASE_METHOD(OperationFixture,
                 "A loaded bay's path stops short of the nozzle once the switch reads empty",
                 "[ams][cfs][path]") {
    feed(json{{"filament_switch_sensor filament_sensor", json{{"filament_detected", true}}}});
    report_loaded(0);
    REQUIRE(backend().get_slot_info(0).status == SlotStatus::LOADED);
    CHECK(backend().get_slot_filament_segment(0) == PathSegment::NOZZLE);

    // A switch that has not reported leaves the box's word.
    CfsTestAccess::set_filament_sensor(backend(), /*seen=*/false, /*detected=*/false);
    CHECK(backend().get_slot_filament_segment(0) == PathSegment::NOZZLE);

    // Explicitly empty while the box still names the bay.
    CfsTestAccess::set_filament_sensor(backend(), /*seen=*/true, /*detected=*/false);
    CHECK(backend().get_slot_filament_segment(0) == PathSegment::OUTPUT);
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
}

TEST_CASE_METHOD(OperationFixture, "The instruction goes when the module drops the stopped command",
                 "[ams][cfs][operation]") {
    json waiting = operation("change", "waiting", {{"heat", "done"}, {"insert", "active"}});
    waiting["message"] = "The External spool is next. Insert the External filament, then resume.";
    feed_operation(waiting);
    REQUIRE(status_line() == waiting["message"].get<std::string>());

    // clear_resume_recovery: the job ended or its recovery was cleared.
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

TEST_CASE_METHOD(OperationFixture,
                 "The module's failure replaces the sensor verdict that landed before it",
                 "[ams][cfs][operation]") {
    CfsTestAccess::set_filament_sensor(backend(), true, false);
    CfsTestAccess::force_phase_intent(backend(), AmsAction::LOADING);
    const StepList plan = {{"load", "active"}, {"heat", "pending"}, {"purge", "pending"}};
    feed_operation(operation("change", "running", plan));

    // The script's answer arrives before the frame that says the load failed.
    CfsTestAccess::complete_action(backend());
    REQUIRE(published_action() == AmsAction::ERROR);

    json failed = operation("change", "failed", plan);
    failed["message"] =
        "Box 1, slot 2 load failed: CFS did not respond during load. Resume to try again.";
    feed_operation(failed);

    CHECK(published_action() == AmsAction::IDLE);
    CHECK(status_line() == failed["message"].get<std::string>());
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

} // namespace

TEST_CASE_METHOD(OperationFixture,
                 "An External-to-bay change outside a print asks for the second tap",
                 "[ams][cfs][operation]") {
    helix::test::ScopedNoticeCapture notices;
    // The released filament may still sit at the switch: a success, to the sensor.
    CfsTestAccess::set_filament_sensor(backend(), true, true);
    REQUIRE(backend().load_filament(1).success());
    feed_operation(operation("change", "running", kExternalToBay));
    for (size_t i = 0; i <= 1; ++i) {
        feed_operation(external_to_bay_at(i));
    }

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

TEST_CASE_METHOD(OperationFixture,
                 "A console External-to-bay change that ends on its pull step is not a success",
                 "[ams][cfs][operation]") {
    helix::test::ScopedNoticeCapture notices;
    for (size_t i = 0; i <= 1; ++i) {
        feed_operation(external_to_bay_at(i));
    }
    feed(box_frame(json{{"operation", nullptr}}));
    helix::ui::UpdateQueue::instance().drain();

    CHECK(published_action() == AmsAction::IDLE);
    CHECK(backend().get_system_info().operation_stopped);
    CHECK(asks_pull_then_load(status_line()));
    CHECK(notices.all().size() == 1);
}

TEST_CASE_METHOD(OperationFixture,
                 "A console External-to-bay change that fails before its pull is no pull stop",
                 "[ams][cfs][operation]") {
    helix::test::ScopedNoticeCapture notices;
    for (size_t i = 0; i <= 1; ++i) {
        feed_operation(external_to_bay_at(i));
    }
    // _operation_failed outside a print: _op_end, then the gcode error.
    (void)backend().classify_error("!! [BOX]: External spool cut failed: Cut sensor is not in "
                                   "standby. Heater off.",
                                   helix::ClassifyContext{});
    feed(box_frame(json{{"operation", nullptr}}));
    helix::ui::UpdateQueue::instance().drain();

    CHECK(published_action() == AmsAction::IDLE);
    CHECK(backend().get_system_info().operation_stopped);
    CHECK_FALSE(asks_pull_then_load(status_line()));
    CHECK(notices.all().empty());
}

TEST_CASE_METHOD(OperationFixture, "In a print the pull stop leaves the instruction to the module",
                 "[ams][cfs][operation]") {
    helix::test::ScopedNoticeCapture notices;
    CfsTestAccess::set_print_lifecycle(backend(), PrintState::Paused);
    CfsTestAccess::set_filament_sensor(backend(), true, true);
    REQUIRE(backend().load_filament(1).success());
    for (size_t i = 0; i <= 1; ++i) {
        feed_operation(external_to_bay_at(i));
    }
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

TEST_CASE_METHOD(OperationFixture, "An External unload that ends after its pull step is a success",
                 "[ams][cfs][operation]") {
    helix::test::ScopedNoticeCapture notices;
    // _unload_external waits at pull until the user has pulled the filament out.
    feed_operation(
        operation("unload", "running", {{"heat", "done"}, {"cut", "done"}, {"pull", "active"}}));
    feed(box_frame(json{{"operation", nullptr}}));
    helix::ui::UpdateQueue::instance().drain();

    CHECK(published_action() == AmsAction::IDLE);
    CHECK_FALSE(backend().get_system_info().operation_stopped);
    CHECK(notices.all().empty());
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

TEST_CASE_METHOD(OperationFixture, "A temperature step that lowers the nozzle reads as a cool-down",
                 "[ams][cfs][operation]") {
    feed(json{{"extruder", json{{"temperature", 240.0}, {"target", 240.0}}}});
    feed_operation(operation("change", "running",
                             {{"heat", "done"},
                              {"cut", "done"},
                              {"unload", "done"},
                              {"load", "done"},
                              {"purge", "active"},
                              {"temperature", "pending"},
                              {"return", "pending"}}));
    REQUIRE(model_labels()[5] == "Heat nozzle");
    const int revision = AmsState::instance().system_info()->operation_steps_revision;

    feed_operation(change_at_temperature(220.0));

    CHECK(model_labels()[5] == "Cool nozzle");
    CHECK(published_action() != AmsAction::HEATING);
    // The bar rebuilds to show the new label.
    CHECK(AmsState::instance().system_info()->operation_steps_revision != revision);

    // Reaching the print temperature does not turn it back into a heat step.
    feed(json{{"extruder", json{{"temperature", 221.0}}}});
    feed_operation(change_at_temperature(220.0));
    CHECK(model_labels()[5] == "Cool nozzle");
}

TEST_CASE_METHOD(OperationFixture, "A temperature step that raises the nozzle reads as heating",
                 "[ams][cfs][operation]") {
    feed(json{{"extruder", json{{"temperature", 200.0}, {"target", 210.0}}}});
    feed_operation(change_at_temperature(220.0));

    CHECK(model_labels()[5] == "Heat nozzle");
    CHECK(published_action() == AmsAction::HEATING);
}

// Between _op_start and the first _op_step no step is active: an unload or a swap
// turns the heater on, homes (HOME_IF_NEEDED AXIS=XY), and only then activates heat.

TEST_CASE_METHOD(OperationFixture, "A command homing before its heat step shows heat as current",
                 "[ams][cfs][operation][sidebar]") {
    open_sidebar();
    feed_operation(operation("unload", "running",
                             {{"heat", "pending"}, {"cut", "pending"}, {"unload", "pending"}}));

    CHECK(phase() == 0);
    CHECK(published_action() == AmsAction::HEATING);
    CHECK(bar_active() == 0);
}

TEST_CASE_METHOD(OperationFixture, "A bay load that has not begun its feed marks no step",
                 "[ams][cfs][operation]") {
    // A cold bay load: load, heat, purge. The heat waits until after the feed.
    feed_operation(operation("load", "running",
                             {{"load", "pending"}, {"heat", "pending"}, {"purge", "pending"}}));

    CHECK(phase() == -1);
    CHECK(published_action() == AmsAction::LOADING);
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
                              {"heat", "active"},
                              {"load", "pending"},
                              {"purge", "pending"},
                              {"return", "pending"}}));
    CHECK(phase() == 1);
    CHECK(published_action() == AmsAction::HEATING);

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

    feed_operation(operation("runout", "running",
                             {{"unload", "done"},
                              {"heat", "done"},
                              {"unload", "done"},
                              {"load", "done"},
                              {"purge", "done"},
                              {"return", "active"}}));
    CHECK(phase() == 5);
    CHECK(published_action() == AmsAction::LOADING);
}

// RESUME (prepare_resume): heat, purge, temperature, or temperature alone when the
// prepared change left the filament primed. A failure stops it with its message.

TEST_CASE_METHOD(OperationFixture, "A resume walks heat, purge and the print temperature",
                 "[ams][cfs][operation]") {
    feed(json{{"extruder", json{{"temperature", 140.0}, {"target", 140.0}}}});
    feed_operation(
        operation("resume", "running",
                  {{"heat", "pending"}, {"purge", "pending"}, {"temperature", "pending"}}));
    CHECK(steps()->running_step_operation() == StepOperationType::LOAD_FRESH);
    CHECK(model_labels() == std::vector<std::string>{"Heat nozzle", "Purge", "Heat nozzle"});

    json op = operation("resume", "running",
                        {{"heat", "done"}, {"purge", "done"}, {"temperature", "active"}});
    op["steps"][2]["temperature"] = 215.0;
    feed_operation(op);
    CHECK(phase() == 2);
    CHECK(model_labels()[2] == "Heat nozzle");
    CHECK(published_action() == AmsAction::HEATING);
}

TEST_CASE_METHOD(OperationFixture, "A resume that fails shows why", "[ams][cfs][operation]") {
    feed_operation(operation("resume", "running",
                             {{"heat", "done"}, {"purge", "active"}, {"temperature", "pending"}}));
    json failed = operation("resume", "failed",
                            {{"heat", "done"}, {"purge", "active"}, {"temperature", "pending"}});
    failed["message"] = "RESUME preparation failed: CFS did not respond during load";
    feed_operation(failed);

    CHECK(published_action() == AmsAction::IDLE);
    CHECK(backend().get_system_info().operation_stopped);
    CHECK(status_line() == failed["message"].get<std::string>());
}

TEST_CASE_METHOD(OperationFixture,
                 "A heat-up that overshoots during the temperature step stays a heat-up",
                 "[ams][cfs][operation]") {
    // RESUME after a stop in a print: the stop set M104 S140, and a primed resume
    // plans the temperature step alone.
    feed(json{{"extruder", json{{"temperature", 140.0}, {"target", 140.0}}}});
    json op = operation("resume", "running", {{"temperature", "active"}});
    op["steps"][0]["temperature"] = 215.0;
    feed_operation(op);
    REQUIRE(model_labels()[0] == "Heat nozzle");
    const int revision = AmsState::instance().system_info()->operation_steps_revision;

    // elapsed ticks, so the same frame comes again every second through the wait.
    feed(json{{"extruder", json{{"temperature", 219.0}}}});
    op["elapsed"] = 30;
    feed_operation(op);

    CHECK(model_labels()[0] == "Heat nozzle");
    CHECK(published_action() == AmsAction::HEATING);
    CHECK(AmsState::instance().system_info()->operation_steps_revision == revision);
}

TEST_CASE_METHOD(OperationFixture, "A cool-down does not carry into the next command",
                 "[ams][cfs][operation]") {
    feed(json{{"extruder", json{{"temperature", 240.0}}}});
    feed_operation(change_at_temperature(220.0));
    REQUIRE(model_labels()[5] == "Cool nozzle");

    // The next change starts before a null frame was seen between them.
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

TEST_CASE_METHOD(OperationFixture, "A paused stop is applied once, not on every resent frame",
                 "[ams][cfs][operation]") {
    helix::LogCapture log;
    json waiting = operation("change", "waiting", {{"heat", "done"}, {"insert", "active"}});
    waiting["message"] = "The External spool is next. Insert the External filament, then resume.";
    for (int elapsed = 0; elapsed < 5; ++elapsed) {
        waiting["elapsed"] = elapsed;
        feed_operation(waiting);
    }
    CHECK(log.count_containing("box.operation stopped: ") == 1);

    // A new instruction is applied.
    waiting["message"] = "Box 1, slot 2 load failed: CFS did not respond during load. Resume to "
                         "try again.";
    feed_operation(waiting);
    CHECK(log.count_containing("box.operation stopped: ") == 2);
    CHECK(status_line() == waiting["message"].get<std::string>());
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

TEST_CASE_METHOD(OperationFixture, "An earlier stop does not settle the app's next command",
                 "[ams][cfs][operation]") {
    feed_operation(stale_waiting(40));
    CfsTestAccess::set_filament_sensor(backend(), true, true);
    CfsTestAccess::force_phase_intent(backend(), AmsAction::LOADING);

    // The load finishes inside one reactor slice: no frame of its own, and the
    // old stop is resent before the script answers.
    feed_operation(stale_waiting(41));
    CfsTestAccess::complete_action(backend());

    CHECK(published_action() == AmsAction::IDLE);
    CHECK_FALSE(backend().get_system_info().operation_stopped);
}

TEST_CASE_METHOD(OperationFixture, "A new stop after the app's dispatch still settles it",
                 "[ams][cfs][operation]") {
    feed_operation(stale_waiting(40));
    CfsTestAccess::set_filament_sensor(backend(), true, false);
    CfsTestAccess::force_phase_intent(backend(), AmsAction::LOADING);

    // Its own stop, with no running frame seen: Operation.stop() restarts elapsed.
    feed_operation(stale_waiting(0));
    CfsTestAccess::complete_action(backend());

    CHECK(published_action() == AmsAction::IDLE);
    CHECK(backend().get_system_info().operation_stopped);
}
