// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_select.h"
#include "ui_print_preparation_manager.h"
#include "ui_print_start_controller.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/moonraker_client_mock_test_access.h"
#include "../test_helpers/print_select_panel_fixture.h"
#include "../test_helpers/print_start_controller_test_access.h"
#include "../test_helpers/print_start_grace.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/step_operation_helpers.h"
#include "../test_helpers/widget_in_tree.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "file_analysis.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lane_pa_applier.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "print_start_inputs.h"
#include "printer_capabilities_state.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <algorithm>
#include <lvgl.h>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::PrintJobState;
using helix::test::set_wire_state;
using helix::ui::UpdateQueue;

// PrintStartController driving a start with no file view.
//
// With set_prep_manager() and set_file_facts() the controller is ready
// without a detail view, its gates read the facts, and every way a start
// ends without a print reaches the cancelled callback exactly once.

namespace {

class NoDetailFixture : private helix::PrintSelectGlobalStateReset, public LVGLUITestFixture {
  public:
    NoDetailFixture() : client(MoonrakerClientMock::PrinterType::VORON_24, 100.0) {
        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(client, get_printer_state());
        prep = std::make_unique<helix::ui::PrintPreparationManager>();
        prep->set_dependencies(api.get(), &get_printer_state());
        controller =
            std::make_unique<helix::ui::PrintStartController>(get_printer_state(), api.get());
        controller->set_prep_manager(prep.get());
        controller->set_on_print_started([this]() { ++started; });
        controller->set_on_print_cancelled([this]() { ++cancelled; });
        helix::test::wait_out_print_start_grace();
    }

    ~NoDetailFixture() override {
        auto& ps = get_printer_state();
        if (ps.print_state().has_preparing_job()) {
            ps.print_state().retire_preparing(helix::PreparingExit::Superseded);
        }
        set_wire_state(ps, PrintJobState::STANDBY);
        drain();
        controller.reset();
        prep.reset();
        api.reset();
        client.disconnect();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty(6);
    }

    MoonrakerClientMock client;
    std::unique_ptr<MoonrakerAPI> api;
    std::unique_ptr<helix::ui::PrintPreparationManager> prep;
    std::unique_ptr<helix::ui::PrintStartController> controller;
    int started = 0;
    int cancelled = 0;
};

helix::FileStartFacts facts_for(const std::string& filename) {
    helix::FileStartFacts facts;
    facts.filename = filename;
    facts.palette.colors = {"#FF0000"};
    facts.palette.materials = {"PLA"};
    facts.tools_used = {0};
    facts.tool_grams = {3.5};
    return facts;
}

} // namespace

TEST_CASE_METHOD(NoDetailFixture, "a controller with a prep manager and facts needs no detail view",
                 "[print_start_controller]") {
    CHECK_FALSE(controller->is_ready()); // no file yet
    controller->set_file_facts(facts_for("cube.gcode"));
    controller->set_file("cube.gcode", "", {"#FF0000"});
    CHECK(controller->is_ready());

    const auto ctx = PrintStartControllerTestAccess::gather(*controller);
    CHECK(ctx.has_file_facts);
    CHECK(ctx.tools_used == std::set<int>{0});
    CHECK(ctx.tool_grams == std::vector<double>{3.5});
    CHECK(ctx.filament_materials == std::vector<std::string>{"PLA"});

    helix::PrintStartContext expected;
    helix::fill_file_context(expected, facts_for("cube.gcode"));
    CHECK(ctx.mappings.size() == expected.mappings.size());
    CHECK(ctx.effective_remap == expected.effective_remap);

    SECTION("without facts the file half stays empty") {
        helix::ui::PrintStartController bare(get_printer_state(), api.get());
        bare.set_prep_manager(prep.get());
        bare.set_file("cube.gcode", "", {});
        CHECK(bare.is_ready());
        CHECK_FALSE(PrintStartControllerTestAccess::gather(bare).has_file_facts);
    }
}

TEST_CASE_METHOD(NoDetailFixture, "a start that cannot go ends through the cancelled callback once",
                 "[print_start_controller]") {
    controller->set_file_facts(facts_for("cube.gcode"));
    controller->set_file("cube.gcode", "", {"#FF0000"});

    // A busy printer.
    set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    controller->initiate();
    drain();
    CHECK(cancelled == 1);
    set_wire_state(get_printer_state(), PrintJobState::STANDBY);
    drain();

    // No prep manager.
    helix::ui::PrintStartController bare(get_printer_state(), api.get());
    int bare_cancelled = 0;
    bare.set_on_print_cancelled([&bare_cancelled]() { ++bare_cancelled; });
    bare.set_file("cube.gcode", "", {});
    PrintStartControllerTestAccess::execute(bare);
    drain();
    CHECK(bare_cancelled == 1);

    // A filament operation under way.
    auto unloading = std::make_unique<helix::RunningOpBackend>();
    unloading->action = helix::AmsAction::UNLOADING;
    unloading->running = helix::StepOperationType::UNLOAD;
    helix::AmsState::instance().set_backend(std::move(unloading));
    struct Unset {
        ~Unset() {
            helix::AmsState::instance().set_backend(nullptr);
        }
    } unset;
    // The refusal is what says so; a start that went on would end for some other reason
    // with some other notice.
    std::vector<std::string> warnings;
    helix::ui::set_test_notification_warning_hook(
        [&warnings](const std::string& m) { warnings.push_back(m); });
    struct Unhook {
        ~Unhook() {
            helix::ui::set_test_notification_warning_hook(nullptr);
        }
    } unhook;

    controller->initiate();
    drain();
    CHECK(cancelled == 2);
    CHECK(std::count(warnings.begin(), warnings.end(),
                     "Wait for the current filament operation to finish") == 1);
    bool reprint_failed = false;
    controller->initiate_reprint("cube.gcode", "", {0}, nullptr,
                                 [&reprint_failed]() { reprint_failed = true; });
    drain();
    CHECK(reprint_failed);
    CHECK(started == 0);
}

namespace {

/// The lane table's companion present and the file's analysis never answering, so the
/// screen's start is held for the table until the wait runs out.
class HeldStartFixture : public NoDetailFixture {
  public:
    HeldStartFixture() {
        helix::PluginFeatureEntry entry;
        entry.version = helix::kFileAnalysisMinVersion;
        entry.available = true;
        entry.enabled = true;
        auto& plugin = get_printer_state().plugin_status_state();
        plugin.set_installed(true);
        plugin.set_features({{helix::kFileAnalysisFeature, entry}});
        helix::MoonrakerClientMockTestAccess::set_method_handler(
            client, helix::kFileAnalysisRpc,
            [](MoonrakerClientMock*, const json&, helix::SharedCallback<void(const json&)>,
               helix::SharedCallback<void(const MoonrakerError&)>) -> bool { return true; });
        helix::MoonrakerClientMockTestAccess::set_method_handler(
            client, "printer.print.start",
            [this](MoonrakerClientMock*, const json&,
                   helix::SharedCallback<void(const json&)> success_cb,
                   helix::SharedCallback<void(const MoonrakerError&)>) -> bool {
                ++print_starts;
                success_cb(json{{"result", "ok"}});
                return true;
            });
        helix::lane_pa::applier().update_from_status({{"helix_lane_pa", {{"available", true}}}});
        controller->set_file_facts(facts_for("cube.gcode"));
        controller->set_file("cube.gcode", "", {"#FF0000"});
    }
    ~HeldStartFixture() override {
        helix::lane_pa::applier().detach();
        helix::lane_pa::applier().update_from_status({{"helix_lane_pa", {{"available", false}}}});
        auto& plugin = get_printer_state().plugin_status_state();
        plugin.set_features({});
        plugin.set_installed(false);
    }

    /// Run past the table wait, so a held start that is still owed fires.
    void outwait_table() {
        process_lvgl(static_cast<int>(helix::lane_pa::LanePaApplier::kTableWaitMs) + 200);
        drain();
    }

    int print_starts = 0;
};

} // namespace

TEST_CASE_METHOD(HeldStartFixture,
                 "a start held for the lane table goes unless Stop or the printer ends it",
                 "[print_start_controller][lane_pa]") {
    PrintStartControllerTestAccess::execute(*controller);
    drain();
    auto& print = get_printer_state().print_state();
    REQUIRE(print.has_preparing_job());
    CHECK(print_starts == 0);
    int starts = 0;
    int cancels = 0;

    SECTION("nothing ends it") {
        starts = 1;
    }
    SECTION("Stop: the job is withdrawn") {
        print.retire_preparing(helix::PreparingExit::Cancelled);
        cancels = 1;
    }
    SECTION("another job began preparing in the wait") {
        print.retire_preparing(helix::PreparingExit::Cancelled);
        print.begin_preparing(helix::PrintJobRef{"other.gcode", "", ""});
        cancels = 1;
    }
    SECTION("the applier detaches") {
        helix::lane_pa::applier().detach();
        drain();
        cancels = 1;
    }
    SECTION("the controller is gone first: nothing is left to report to") {
        controller.reset();
    }
    outwait_table();
    CHECK(print_starts == starts);
    CHECK(cancelled == cancels);
}

// Starting a print from print select stays blocked while one runs.
//
// print_select_can_print drives the detail view's Print button (disabled at 0)
// and print_select_blocked_reason carries the one-line why shown beside it.
// The state-transition observers are registered by setup(), so the fixture
// builds the real XML tree and runs setup() the way the app does; without it
// the panel still computes a correct initial state but never reacts to a
// transition. The second case pins the init-time compute alone, which is the
// mid-print entry path: the panel's subjects are created while the enum
// already holds PRINTING, so no transition ever fires
// (prestonbrown/helixscreen#1395).

namespace {

/// The real panel over the real XML: subjects, widget tree and the
/// state-transition observers that setup() registers.
struct StartBlockedFixture : public LVGLUITestFixture {
    StartBlockedFixture() {
        panel_ = std::make_unique<PrintSelectPanel>(state(), nullptr);
        panel_->init_subjects();
        root_ = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "print_select_panel", nullptr));
        REQUIRE(root_ != nullptr);
        panel_->setup(root_, test_screen());
    }

    ~StartBlockedFixture() override {
        // XML tree first: its bindings observe subjects the panel owns.
        UpdateQueue::instance().drain();
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        root_ = nullptr;
        UpdateQueue::instance().drain();
        panel_.reset();
        UpdateQueue::instance().drain();
    }

    void set_print_state(PrintState s) {
        lv_subject_set_int(state().print_state().get_print_lifecycle_subject(),
                           static_cast<int>(s));
        UpdateQueue::instance().drain();
    }

    /// set_job_queue_available() defers its subject write through UpdateQueue
    void set_job_queue(bool available) {
        state().capabilities_state().set_job_queue_available(available);
        UpdateQueue::instance().drain();
    }

    int can_print() const {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "print_select_can_print"));
    }

    int button_mode() const {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "print_select_button_mode"));
    }

    std::string button_label() const {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "print_select_button_label");
        return s ? lv_subject_get_string(s) : std::string("<missing>");
    }

    std::string button_icon() const {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "print_select_button_icon");
        return s ? lv_subject_get_string(s) : std::string("<missing>");
    }

    std::string blocked_reason() const {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "print_select_blocked_reason");
        return s ? lv_subject_get_string(s) : std::string("<missing>");
    }

    std::unique_ptr<PrintSelectPanel> panel_;
    lv_obj_t* root_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(StartBlockedFixture, "print select blocks start and states why while printing",
                 "[print_select][1395]") {
    // Idle baseline: printable, no reason on screen.
    set_print_state(PrintState::Idle);
    REQUIRE(can_print() == 1);
    CHECK(blocked_reason().empty());

    // Every state that holds the machine blocks the start and says why.
    for (PrintState s : {PrintState::Printing, PrintState::Paused}) {
        set_print_state(s);
        CAPTURE(static_cast<int>(s));
        CHECK(can_print() == 0);
        CHECK_FALSE(blocked_reason().empty());
        // No job_queue component: the button stays Print.
        CHECK(button_mode() == 0);
        CHECK(button_label() == "Print");
        CHECK(button_icon() == "print");
    }

    // Terminal states release the block and clear the reason.
    for (PrintState s : {PrintState::Complete, PrintState::Cancelled, PrintState::Error}) {
        set_print_state(s);
        CAPTURE(static_cast<int>(s));
        CHECK(can_print() == 1);
        CHECK(blocked_reason().empty());
    }
}

TEST_CASE_METHOD(StartBlockedFixture,
                 "print select offers Add to Queue while printing when "
                 "Moonraker has the job_queue component",
                 "[print_select][queue]") {
    set_job_queue(true);

    for (PrintState s : {PrintState::Printing, PrintState::Paused}) {
        set_print_state(s);
        CAPTURE(static_cast<int>(s));
        // Queue mode: the button stays enabled, relabels, swaps to the
        // queue's clock icon, and the reason line becomes the queue hint
        // instead of a block.
        CHECK(can_print() == 1);
        CHECK(button_mode() == 1);
        CHECK(button_label() == "Add to Queue");
        CHECK(button_icon() == "progress_clock");
        CHECK(blocked_reason() == "Starts after the current print");
    }

    // The print ending while the detail view is open flips everything back.
    set_print_state(PrintState::Complete);
    CHECK(can_print() == 1);
    CHECK(button_mode() == 0);
    CHECK(button_label() == "Print");
    CHECK(button_icon() == "print");
    CHECK(blocked_reason().empty());
}

TEST_CASE_METHOD(LVGLUITestFixture, "a panel initialized mid-print starts blocked",
                 "[print_select][1395]") {
    // The state holds BEFORE the panel's subjects exist, which is the mid-print
    // entry path: no transition ever fires after init, so only the init-time
    // update_print_button_state() call can have published the blocked state.
    lv_subject_set_int(state().print_state().get_print_lifecycle_subject(),
                       static_cast<int>(PrintState::Printing));

    auto panel = std::make_unique<PrintSelectPanel>(state(), nullptr);
    panel->init_subjects();

    lv_subject_t* can_print = lv_xml_get_subject(nullptr, "print_select_can_print");
    REQUIRE(can_print != nullptr);
    CHECK(lv_subject_get_int(can_print) == 0);

    lv_subject_t* reason = lv_xml_get_subject(nullptr, "print_select_blocked_reason");
    REQUIRE(reason != nullptr);
    CHECK_FALSE(std::string(lv_subject_get_string(reason)).empty());

    UpdateQueue::instance().drain();
    panel.reset();
    UpdateQueue::instance().drain();
}
