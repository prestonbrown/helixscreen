// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Toolchange narration to step display: AFC console lines through the real
// GcodeNarrationRouter, and the step templates the AMS sidebar renders.

#include "ui_ams_sidebar.h"
#include "ui_step_progress.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/afc_test_access.h"
#include "../test_helpers/ams_sidebar_xml.h"
#include "../test_helpers/gcode_narration_router_test_access.h"
#include "../test_helpers/widget_in_tree.h"
#include "ams_backend_afc.h"
#include "ams_backend_happy_hare.h"
#include "ams_state.h"
#include "app_globals.h"
#include "connection_state.h"
#include "core/update_queue.h"
#include "gcode_narration_router.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp" // libhv-bundled nlohmann::json, same header the router uses

using namespace helix;

namespace {

// AFC backend constructed with (nullptr, nullptr) — same idiom as
// AfcToolchangeTestHelper in test_afc_toolchange.cpp. AFC overrides
// toolchange_phase_template() + match_narration_phase(), which is exactly the
// step model the router needs to resolve a `//` narration line to an index.
void install_afc_backend() {
    auto afc = std::make_unique<AmsBackendAfc>(nullptr, nullptr);
    // Stock AFC.cfg has tool_cut on: the swap's steps carry the cut.
    AfcTestAccess::load_afc_cfg(*afc, AfcTestAccess::kStockAfcCfg);
    AmsState::instance().set_backend(std::move(afc));
}

// AmsState is a process-wide singleton; init_subjects is a no-op once
// initialized so toolchange_step persists between cases. Establish a known
// LOAD_SWAP + sentinel(-1) baseline so each test is order-independent.
void reset_step_baseline() {
    AmsState::instance().init_subjects(true);
    AmsState::instance().set_active_step_operation(StepOperationType::LOAD_SWAP);
    AmsState::instance().set_narration_phase(-1, "");
    install_afc_backend();
}

int current_step() {
    return lv_subject_get_int(AmsState::instance().get_toolchange_step_subject());
}

std::string current_detail() {
    const char* s = lv_subject_get_string(AmsState::instance().get_ams_action_detail_subject());
    return s ? std::string(s) : std::string();
}

// An AFC backend whose action and loaded lane the test sets, so AmsState's
// backend sync carries an operation's start and end the way a live AFC does
// (the action arrives through sync_from_backend(), not set_action()).
class ScriptedAfcBackend : public AmsBackendAfc {
  public:
    ScriptedAfcBackend() : AmsBackendAfc(nullptr, nullptr) {
        AfcTestAccess::load_afc_cfg(*this, AfcTestAccess::kStockAfcCfg);
    }

    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendAfc::get_system_info();
        info.action = action;
        info.current_slot = current_slot;
        return info;
    }

    /// One AFC-object status frame through the backend's own parser, without the
    /// AmsState sync, so the next sync_action() carries it.
    void feed_afc(const nlohmann::json& afc) {
        nlohmann::json params;
        params["AFC"] = afc;
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    AmsAction action = AmsAction::IDLE;
    int current_slot = -1;
};

void sync_action(ScriptedAfcBackend* backend, AmsAction action) {
    backend->action = action;
    {
        std::lock_guard<std::mutex> lock(AfcTestAccess::mutex(*backend));
        AfcTestAccess::system_info(*backend).action = action;
    }
    AmsState::instance().sync_from_backend();
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "Toolchange narration E2E - on_notify_gcode_response parses Moonraker envelope",
                 "[narration][ui_integration]") {
    reset_step_baseline();
    GcodeNarrationRouter router(nullptr, nullptr);

    // Flat params form: {"params": ["// AFC_Brush: Clean Nozzle"]}
    nlohmann::json flat = {{"params", nlohmann::json::array({"// AFC_Brush: Clean Nozzle"})}};
    GcodeNarrationRouterTestAccess::notify(router, flat);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(current_step() == 5); // brush

    // Reset, then the nested params form: {"params": [["// Purge"]]}
    AmsState::instance().set_narration_phase(-1, "");
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(current_step() == -1);

    nlohmann::json nested = {
        {"params", nlohmann::json::array({nlohmann::json::array({"// Purge"})})}};
    GcodeNarrationRouterTestAccess::notify(router, nested);
    REQUIRE(current_detail() == std::string("Purge to bucket"));
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(current_step() == 4); // poop, not feed (3)
    // Single-writer guarantee: the phase label survives the drain.
    REQUIRE(current_detail() == std::string("Purge to bucket"));
}

// AFC's do_poop_kick_wipe runs poop -> wipe -> kick -> wipe (AFC.py v1.2.0:1390-1413; inline in
// TOOL_LOAD at v1.1.0:1417-1440), all four narrating at the shipped default variable_verbose: 1.
// The template therefore orders brush before kick, and the published index never decreases.
TEST_CASE_METHOD(LVGLTestFixture,
                 "Toolchange narration - stock AFC wipe order never rewinds the bar",
                 "[ams][afc][narration][stepbar]") {
    reset_step_baseline();
    GcodeNarrationRouter router(nullptr, nullptr);

    // Verbatim shapes AFC emits, in TOOL_UNLOAD's order: the lane is named, then cut, and the
    // retract that follows narrates nothing until the unload is done.
    struct Step {
        const char* line;
        int index;
        const char* detail;
    };
    const Step stock_toolchange[] = {
        {"// Heat nozzle", 0, "Heat nozzle"},
        {"Unloading lane1", 1, "Cut tip"},
        {"// AFC_Cut: Cut Filament", 1, "Cut tip"},
        {"Lane lane1 unload done t:0", 2, "Unload filament"},
        {"Loading lane2", 3, "Feed filament"},
        {"// AFC_Poop: Starting poop", 4, "Purge to bucket"},
        {"// AFC_Brush: Clean Nozzle", 5, "Brush nozzle"},
        {"// AFC_Kick: Starting Filament Kick", 6, "Kick away"},
        {"// AFC_Brush: Clean Nozzle", 6, "Kick away"}, // the second wipe
        {"lane2 is now loaded in toolhead t:0", 7, "Load complete"},
    };
    for (const Step& step : stock_toolchange) {
        CAPTURE(step.line);
        GcodeNarrationRouterTestAccess::feed(router, step.line);
        // The label is published synchronously, and survives the drain.
        REQUIRE(current_detail() == std::string(step.detail));
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(current_step() == step.index);
        REQUIRE(current_detail() == std::string(step.detail));
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Toolchange narration - the phase latch re-arms and follows the operation",
                 "[ams][afc][narration][stepbar]") {
    reset_step_baseline();
    auto& ams = AmsState::instance();
    GcodeNarrationRouter router(nullptr, nullptr);
    auto publish = [&](int index, const char* label) {
        ams.set_narration_phase(index, label);
        helix::ui::UpdateQueue::instance().drain();
        return current_step();
    };
    auto set_operation = [&](StepOperationType op) {
        ams.set_active_step_operation(op);
        helix::ui::UpdateQueue::instance().drain();
    };

    // The sidebar re-asserting the current operation keeps the latch armed.
    REQUIRE(publish(6, "Kick away") == 6);
    set_operation(StepOperationType::LOAD_SWAP);
    REQUIRE(publish(5, "Brush nozzle") == 6);
    CHECK(current_detail() == std::string("Kick away"));

    // An explicit clear re-arms it.
    REQUIRE(publish(-1, "") == -1);
    REQUIRE(publish(3, "Feed filament") == 3);

    // So does a restart from the heat: index 0 is every template's first phase.
    REQUIRE(publish(0, "Heat nozzle") == 0);
    REQUIRE(publish(3, "Feed filament") == 3);

    // So does the operation ending. set_action only acts on a change.
    ams.set_action(AmsAction::LOADING);
    REQUIRE(publish(7, "Load complete") == 7);
    ams.set_action(AmsAction::IDLE);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(current_step() == -1);
    REQUIRE(publish(2, "Unload filament") == 2);

    // Indices are template-relative: one with no phase id is dropped with the operation.
    REQUIRE(publish(7, "Load complete") == 7);
    set_operation(StepOperationType::UNLOAD);
    CHECK(current_step() == -1);
    REQUIRE(publish(2, "Retract filament") == 2);

    // A phase the template lacks resolves once an operation that has it is known, and is
    // re-resolved against each template after that.
    publish(-1, "");
    set_operation(StepOperationType::LOAD_FRESH);
    GcodeNarrationRouterTestAccess::feed(router, "Lane lane1 unload done t:0");
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(current_step() == -1);
    set_operation(StepOperationType::LOAD_SWAP);
    CHECK(current_step() == 2);
    CHECK(current_detail() == std::string("Unload filament"));
    set_operation(StepOperationType::UNLOAD);
    CHECK(current_step() == 2);
    CHECK(current_detail() == std::string("Retract filament"));

    set_operation(StepOperationType::LOAD_SWAP);
    publish(-1, "");
}

namespace {

/// The production sidebar over a scripted AFC backend with a lane loaded, so an
/// externally started operation takes the sidebar's own detection path.
struct NarratedSidebarFixture : public XMLTestFixture {
    NarratedSidebarFixture() {
        // init_subjects(true) is a no-op on an AmsState another case initialized
        // without XML registration, which leaves the sidebar's bindings unbound.
        AmsState::instance().deinit_subjects();
        auto backend = std::make_unique<ScriptedAfcBackend>();
        backend_ = backend.get();
        backend_->current_slot = 0;
        AmsState::instance().set_backend(std::move(backend));
        AmsState::instance().init_subjects(true);
        AmsState::instance().set_active_step_operation(StepOperationType::LOAD_SWAP);
        AmsState::instance().set_narration_phase(-1, "");
        AmsState::instance().sync_from_backend();

        helix::test::register_ams_sidebar_xml();
        panel_ = lv_obj_create(test_screen());
        const char* attrs[] = {"name", "ams_operation_sidebar", nullptr};
        root_ = static_cast<lv_obj_t*>(lv_xml_create(panel_, "ams_sidebar", attrs));
        REQUIRE(root_ != nullptr);
        sidebar_ = helix::ui::AmsOperationSidebar::attach(state(), panel_);
        helix::ui::UpdateQueue::instance().drain();
    }

    ~NarratedSidebarFixture() override {
        sidebar_.reset();
        if (panel_ && helix::test::widget_in_tree(panel_)) {
            lv_obj_delete(panel_);
        }
        AmsState::instance().set_narration_phase(-1, "");
        AmsState::instance().set_backend(nullptr);
    }

    [[nodiscard]] std::string status_text() const {
        lv_obj_t* label = lv_obj_find_by_name(root_, "status_label");
        REQUIRE(label != nullptr);
        return lv_label_get_text(label);
    }

    ScriptedAfcBackend* backend_ = nullptr;
    std::unique_ptr<helix::ui::AmsOperationSidebar> sidebar_;
    lv_obj_t* panel_ = nullptr;
    lv_obj_t* root_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(NarratedSidebarFixture,
                 "AMS sidebar keeps the phase an external swap narrated before its bar existed",
                 "[ams][afc][narration][stepbar][sidebar]") {
    GcodeNarrationRouter router(nullptr, nullptr);

    // A finished load, ended by the backend going idle.
    sync_action(backend_, AmsAction::LOADING);
    GcodeNarrationRouterTestAccess::feed(router, "lane2 is now loaded in toolhead t:0");
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(status_text() == std::string("Load complete"));
    sync_action(backend_, AmsAction::IDLE);
    CHECK(status_text() != std::string("Load complete"));

    // AFC narrates the unload a few hundred ms before its action reaches the
    // sidebar, which only then builds the bar for the operation. CHANGE_TOOL has
    // named the incoming lane by then.
    backend_->feed_afc({{"next_lane", "lane20"}});
    GcodeNarrationRouterTestAccess::feed(router, "Unloading lane19");
    helix::ui::UpdateQueue::instance().drain();
    sync_action(backend_, AmsAction::UNLOADING);

    CHECK(AmsState::instance().get_active_step_operation() == StepOperationType::LOAD_SWAP);
    CHECK(current_step() == 1);
    CHECK(status_text() == std::string("Cut tip"));
}

TEST_CASE_METHOD(NarratedSidebarFixture, "AMS sidebar starts its own operation from the first step",
                 "[ams][afc][narration][stepbar][sidebar]") {
    GcodeNarrationRouter router(nullptr, nullptr);

    // Narration seen while idle belongs to no operation this UI starts.
    GcodeNarrationRouterTestAccess::feed(router, "Lane lane19 unload done t:0");
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(current_step() == 2);

    sidebar_->start_operation(StepOperationType::LOAD_SWAP, 1);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(current_step() == 0);
}

namespace {

// An AFC backend fed real AFC-object status frames, so the action AmsState
// syncs is the one the backend's own parser derives.
class FramedAfcBackend : public AmsBackendAfc {
  public:
    FramedAfcBackend() : AmsBackendAfc(nullptr, nullptr) {
        AfcTestAccess::load_afc_cfg(*this, AfcTestAccess::kStockAfcCfg);
    }

    void feed(const nlohmann::json& afc) {
        nlohmann::json params;
        params["AFC"] = afc;
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
        AmsState::instance().sync_from_backend();
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "Toolchange narration survives AFC's Idle between unload and load",
                 "[ams][afc][narration][stepbar][toolchange_hold]") {
    reset_step_baseline();
    auto framed = std::make_unique<FramedAfcBackend>();
    auto* backend = framed.get();
    AmsState::instance().set_backend(std::move(framed));
    AmsState::instance().sync_from_backend();
    GcodeNarrationRouter router(nullptr, nullptr);

    backend->feed({{"current_state", "Unloading"}, {"next_lane", "lane2"}});
    GcodeNarrationRouterTestAccess::feed(router, "// Unloading lane1");
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(current_step() == 2);

    // TOOL_UNLOAD's closing Idle, then the heat wait: still one operation.
    backend->feed({{"current_state", "Idle"}});
    CHECK(current_step() == 2);
    CHECK(current_detail() == std::string("Unload filament"));

    backend->feed({{"current_state", "Loading"}});
    GcodeNarrationRouterTestAccess::feed(router, "// Loading lane2");
    helix::ui::UpdateQueue::instance().drain();
    CHECK(current_step() == 3);

    // CHANGE_TOOL's finally clears next_lane: the operation really ends.
    backend->feed({{"current_state", "Idle"}, {"next_lane", nullptr}});
    CHECK(current_step() == -1);

    AmsState::instance().set_narration_phase(-1, "");
    install_afc_backend();
}

namespace {

void set_nozzle(int temp_c10, int target_c10) {
    auto& temps = get_printer_state().temperature_state();
    lv_subject_set_int(temps.get_active_extruder_target_subject(), target_c10);
    lv_subject_set_int(temps.get_active_extruder_temp_subject(), temp_c10);
    helix::ui::UpdateQueue::instance().drain();
}

int narrate(GcodeNarrationRouter& router, const char* line) {
    GcodeNarrationRouterTestAccess::feed(router, line);
    helix::ui::UpdateQueue::instance().drain();
    return current_step();
}

// AFC's TOOL_LOAD on a cold nozzle, as a Voron V0 with an ACE 2 Pro printed it:
// the lane is announced first, then the heat wait, then (only once the nozzle is
// within AFC's tolerance) the feed, which narrates nothing until the ACE reaches
// the toolhead sensor.
constexpr const char* kLoadingLane = "Loading lane0";
constexpr const char* kHeatWait =
    "Setting extruder temperature to 220.0 and waiting for extruder to reach temperature";
constexpr const char* kAceAdvance = "ACE load: advancing tool_stn 72mm to nozzle for lane0";
constexpr const char* kLoaded = "lane0 is now loaded in toolhead t:6.784";

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "AFC cold load holds the bar on Heat until the nozzle is hot",
                 "[ams][afc][narration][stepbar][heat_hold]") {
    reset_step_baseline();
    auto& ams = AmsState::instance();
    ams.set_active_step_operation(StepOperationType::LOAD_FRESH);
    GcodeNarrationRouter router(nullptr, nullptr);
    // LOAD_FRESH: heat=0, feed=1, poop=2, brush=3, kick=4, load=5.

    SECTION("cold nozzle: heat until within tolerance, then feed") {
        set_nozzle(508, 0);
        narrate(router, kLoadingLane);
        CHECK(narrate(router, kHeatWait) == 0);
        CHECK(current_detail() == std::string("Heat nozzle"));

        set_nozzle(1180, 2200);
        CHECK(current_step() == 0);
        set_nozzle(2137, 2200);
        CHECK(current_step() == 0);
        CHECK(current_detail() == std::string("Heat nozzle"));

        set_nozzle(2151, 2200);
        CHECK(current_step() == 1);
        CHECK(current_detail() == std::string("Feed filament"));

        CHECK(narrate(router, kAceAdvance) == 1);
        // A late temperature dip after the feed began does not pull the bar back.
        set_nozzle(2120, 2200);
        CHECK(current_step() == 1);
        CHECK(narrate(router, kLoaded) == 5);
    }

    SECTION("hot nozzle: no heat wait, the lane goes straight to feed") {
        set_nozzle(2200, 2200);
        CHECK(narrate(router, kLoadingLane) == 1);
        CHECK(current_detail() == std::string("Feed filament"));
    }

    SECTION("the wait is for the temperature the line names, not a stale target") {
        // The heater still holds an older, lower target the nozzle already
        // exceeds; the new one reaches the subject a status frame later.
        set_nozzle(1600, 1500);
        narrate(router, kLoadingLane);
        CHECK(narrate(router, kHeatWait) == 0);
        set_nozzle(1650, 1500);
        CHECK(current_step() == 0);
        set_nozzle(2000, 2200);
        CHECK(current_step() == 0);
        set_nozzle(2150, 2200);
        CHECK(current_step() == 1);
    }

    SECTION("a phase narrated during the wait ends it") {
        set_nozzle(508, 0);
        narrate(router, kLoadingLane);
        REQUIRE(narrate(router, kHeatWait) == 0);
        set_nozzle(900, 2200);
        CHECK(narrate(router, "// AFC_Poop: Starting poop") == 2);
        set_nozzle(2200, 2200);
        CHECK(current_step() == 2);
    }

    ams.set_active_step_operation(StepOperationType::LOAD_SWAP);
    ams.set_narration_phase(-1, "");
    set_nozzle(0, 0);
}

TEST_CASE_METHOD(XMLTestFixture, "A heat hold survives the sidebar settling the operation kind",
                 "[ams][afc][narration][stepbar][heat_hold]") {
    // The narration arrives under the default LOAD_SWAP, then the sidebar
    // builds its bar for LOAD_FRESH mid-wait.
    reset_step_baseline();
    auto& ams = AmsState::instance();
    ams.set_active_step_operation(StepOperationType::LOAD_SWAP);
    GcodeNarrationRouter router(nullptr, nullptr);

    set_nozzle(508, 0);
    narrate(router, kLoadingLane);
    REQUIRE(narrate(router, kHeatWait) == 0);

    ams.set_active_step_operation(StepOperationType::LOAD_FRESH);
    CHECK(current_step() == 0);
    CHECK(current_detail() == std::string("Heat nozzle"));

    set_nozzle(2200, 2200);
    // LOAD_FRESH: heat=0, feed=1.
    CHECK(current_step() == 1);
    CHECK(current_detail() == std::string("Feed filament"));

    ams.set_active_step_operation(StepOperationType::LOAD_SWAP);
    ams.set_narration_phase(-1, "");
    set_nozzle(0, 0);
}

TEST_CASE_METHOD(XMLTestFixture, "AFC cold swap holds Heat before the unload, then resumes it",
                 "[ams][afc][narration][stepbar][heat_hold]") {
    reset_step_baseline();
    GcodeNarrationRouter router(nullptr, nullptr);
    // LOAD_SWAP: heat=0, cut=1, unload=2, feed=3, poop=4, brush=5, kick=6, load=7.

    set_nozzle(450, 0);
    narrate(router, "Unloading lane1");
    CHECK(narrate(router, kHeatWait) == 0);
    set_nozzle(1500, 2200);
    CHECK(current_step() == 0);
    set_nozzle(2160, 2200);
    CHECK(current_step() == 1);
    CHECK(current_detail() == std::string("Cut tip"));

    // TOOL_LOAD of the new lane on the now-hot nozzle: no second wait.
    CHECK(narrate(router, "Loading lane2") == 3);

    AmsState::instance().set_narration_phase(-1, "");
    set_nozzle(0, 0);
}

namespace {

void install_afc_backend_with_cfg(const char* afc_cfg) {
    auto afc = std::make_unique<AmsBackendAfc>(nullptr, nullptr);
    AfcTestAccess::load_afc_cfg(*afc, afc_cfg);
    AmsState::instance().set_backend(std::move(afc));
}

constexpr const char* kFormTipCfg = "[AFC]\nform_tip: True\n";

// AFC's TOOL_UNLOAD with form_tip on and a toolchange_temp below the print
// temperature, as a Voron V0 with an ACE 2 Pro printed it. The lane is named
// first; tip forming then cools, re-heats and reports Done; the retract back to
// the ACE narrates nothing until the unload is done.
constexpr const char* kTipFormUnload[] = {
    "AFC-TIP-FORM: Step 1: Retraction & Nozzle Separation",
    "AFC-TIP-FORM: Waiting for temperature to get to 200.0",
    "AFC-TIP-FORM: Step 2: Cooling Moves",
    "AFC-TIP-FORM: Setting temperature back to 220.0",
};

// AFC_CUT at the shipped variable_verbose: 1 says only "AFC_Cut: Cut Filament" (Cut.cfg);
// the rest print at verbose 2. None of them, nor AFC_Park, marks the cut's end.
constexpr const char* kCutLines[] = {
    "// AFC_Cut: Cut Filament",
    "// AFC_Cut: Retract Filament for Cut",
    "// AFC_Cut: Performing Quick Tip Form",
    "// AFC_Cut: Final Cut...",
    "// AFC_Cut: Push cut tip back into hotend",
    "// AFC_Park: Park Toolhead",
};

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "AFC unload steps follow AFC's cut, tip forming and retract",
                 "[ams][afc][narration][stepbar][unload_steps][cutter]") {
    reset_step_baseline();
    auto& ams = AmsState::instance();
    GcodeNarrationRouter router(nullptr, nullptr);
    const std::vector<const char*> tip(std::begin(kTipFormUnload), std::end(kTipFormUnload));
    const std::vector<const char*> cut(std::begin(kCutLines), std::end(kCutLines));
    struct Step {
        const char* line;
        int step;
        const char* detail = nullptr;
    };
    struct Row {
        const char* name;
        const char* cfg;
        StepOperationType op;
        const char* lane_detail;        // as the lane is named, step 1
        std::vector<const char*> holds; // lines that stay on step 1
        std::vector<Step> then;
    };
    const Row rows[] = {
        // heat, form_tip, unload
        {"tip forming",
         kFormTipCfg,
         StepOperationType::UNLOAD,
         "Form tip",
         tip,
         {{"AFC-TIP-FORM: Done", 2, "Retract filament"}, {"Lane lane0 unload done t:37.5", 2}}},
        // heat, unload
        {"no tip step", "[AFC]\n", StepOperationType::UNLOAD, "Retract filament", {}, {}},
        // heat, form_tip, unload, feed
        {"swap with tip forming",
         kFormTipCfg,
         StepOperationType::LOAD_SWAP,
         "Form tip",
         {},
         {{"AFC-TIP-FORM: Done", 2}, {"Lane lane0 unload done t:37.5", 2}, {"Loading lane1", 3}}},
        // heat, cut, unload
        {"toolhead cut",
         "[AFC]\ntool_cut: True\n",
         StepOperationType::UNLOAD,
         "Cut tip",
         cut,
         {{"Lane lane0 unload done t:41.2", 2}}},
        // heat, cut, form_tip, unload
        {"cut and tip forming",
         "[AFC]\ntool_cut: True\nform_tip: True\n",
         StepOperationType::UNLOAD,
         "Cut tip",
         cut,
         {{"AFC-TIP-FORM: Step 1: Ramming", 2},
          {"AFC-TIP-FORM: Done", 3},
          {"Lane lane0 unload done t:52.9", 3}}},
        // AFC narrates no hub cut, so the plain unload.
        {"hub cut only",
         "[AFC]\n[AFC_hub Turtle_1]\ncut: True\n",
         StepOperationType::UNLOAD,
         "Retract filament",
         {},
         {{"Lane lane0 unload done t:30.4", 1}}},
        // heat, cut, unload, feed
        {"swap with both cutters",
         "[AFC]\ntool_cut: True\n[AFC_hub Turtle_1]\ncut: True\n",
         StepOperationType::LOAD_SWAP,
         "Cut tip",
         {"// AFC_Cut: Cut Filament"},
         {{"Lane lane0 unload done t:44.0", 2}, {"Loading lane1", 3}}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        ams.set_narration_phase(-1, "");
        install_afc_backend_with_cfg(row.cfg);
        ams.set_active_step_operation(row.op);
        set_nozzle(2200, 2200);
        CHECK(narrate(router, "Unloading lane0") == 1);
        CHECK(current_detail() == std::string(row.lane_detail));
        for (const char* line : row.holds) {
            CAPTURE(line);
            CHECK(narrate(router, line) == 1);
        }
        for (const Step& step : row.then) {
            CAPTURE(step.line);
            CHECK(narrate(router, step.line) == step.step);
            if (step.detail != nullptr) {
                CHECK(current_detail() == std::string(step.detail));
            }
        }
    }

    // A cold nozzle heats first, then resumes the tip forming it interrupted.
    ams.set_narration_phase(-1, "");
    install_afc_backend_with_cfg(kFormTipCfg);
    ams.set_active_step_operation(StepOperationType::UNLOAD);
    set_nozzle(450, 0);
    narrate(router, "Unloading lane0");
    CHECK(narrate(router, kHeatWait) == 0);
    set_nozzle(2180, 2200);
    CHECK(current_step() == 1);
    CHECK(narrate(router, kTipFormUnload[0]) == 1);

    ams.set_active_step_operation(StepOperationType::LOAD_SWAP);
    ams.set_narration_phase(-1, "");
    set_nozzle(0, 0);
    install_afc_backend();
}

TEST_CASE_METHOD(NarratedSidebarFixture,
                 "AMS sidebar shows a console unload's own steps, not a swap's",
                 "[ams][afc][narration][stepbar][sidebar][unload_steps]") {
    GcodeNarrationRouter router(nullptr, nullptr);

    SECTION("TOOL_UNLOAD with no lane to load next is an unload") {
        backend_->feed_afc({{"next_lane", nullptr}});
        sync_action(backend_, AmsAction::UNLOADING);
        CHECK(AmsState::instance().get_active_step_operation() == StepOperationType::UNLOAD);
        // UNLOAD with the stock cutter: heat=0, cut=1, unload=2.
        CHECK(narrate(router, "Unloading lane0") == 1);
        CHECK(narrate(router, "Lane lane0 unload done t:1") == 2);
        CHECK(status_text() == std::string("Retract filament"));
    }

    SECTION("an unload under CHANGE_TOOL is the first half of a swap") {
        backend_->feed_afc({{"next_lane", "lane1"}});
        sync_action(backend_, AmsAction::UNLOADING);
        CHECK(AmsState::instance().get_active_step_operation() == StepOperationType::LOAD_SWAP);
    }

    sync_action(backend_, AmsAction::IDLE);
}

TEST_CASE_METHOD(XMLTestFixture, "A heat with no named temperature resumes nothing",
                 "[ams][narration][stepbar][heat_hold][happy_hare]") {
    reset_step_baseline();
    auto& ams = AmsState::instance();
    ams.set_backend(std::make_unique<AmsBackendHappyHare>(nullptr, nullptr));
    ams.set_active_step_operation(StepOperationType::LOAD_SWAP);
    // Happy Hare LOAD_SWAP: heat=0, form_tip=1, cut=2, unload=3, select=4, feed=5.
    // Its actions publish phase ids with no temperature, as sync_narration_step does.
    set_nozzle(2000, 2200);
    ams.apply_narration_phase_id("unload");
    REQUIRE(current_step() == 3);
    ams.apply_narration_phase_id("heat");
    REQUIRE(current_step() == 0);
    // The unload is over; reaching temperature must not bring it back.
    set_nozzle(2200, 2200);
    CHECK(current_step() == 0);
    ams.apply_narration_phase_id("feed");
    CHECK(current_step() == 5);

    ams.set_active_step_operation(StepOperationType::LOAD_SWAP);
    ams.set_narration_phase(-1, "");
    set_nozzle(0, 0);
    install_afc_backend();
}

TEST_CASE_METHOD(XMLTestFixture, "A heat hold does not outlive its connection or backend",
                 "[ams][afc][narration][stepbar][heat_hold]") {
    reset_step_baseline();
    auto& ams = AmsState::instance();
    ams.set_active_step_operation(StepOperationType::LOAD_FRESH);
    GcodeNarrationRouter router(nullptr, nullptr);
    lv_subject_t* conn = get_printer_state().network_state().get_printer_connection_state_subject();
    const int conn_before = lv_subject_get_int(conn);

    set_nozzle(508, 0);
    narrate(router, kLoadingLane);
    REQUIRE(narrate(router, kHeatWait) == 0);

    SECTION("the connection drops") {
        lv_subject_set_int(conn, static_cast<int>(ConnectionState::CONNECTED));
        lv_subject_set_int(conn, static_cast<int>(ConnectionState::DISCONNECTED));
        helix::ui::UpdateQueue::instance().drain();
    }
    SECTION("the backend is replaced") {
        install_afc_backend();
        ams.set_active_step_operation(StepOperationType::LOAD_FRESH);
    }
    SECTION("the action returns to idle") {
        ams.set_action(AmsAction::LOADING);
        ams.set_action(AmsAction::IDLE);
    }
    SECTION("the narration is cleared") {
        ams.set_narration_phase(-1, "");
    }
    SECTION("Klipper is no longer ready") {
        get_printer_state().set_klippy_state_sync(KlippyState::SHUTDOWN);
        helix::ui::UpdateQueue::instance().drain();
    }

    set_nozzle(2200, 2200);
    CHECK(current_step() != 1);

    get_printer_state().set_klippy_state_sync(KlippyState::READY);
    lv_subject_set_int(conn, conn_before);
    ams.set_active_step_operation(StepOperationType::LOAD_SWAP);
    ams.set_narration_phase(-1, "");
    set_nozzle(0, 0);
    install_afc_backend();
}

TEST_CASE_METHOD(XMLTestFixture, "The heat hold's temperature observer follows the subjects",
                 "[ams][afc][narration][stepbar][heat_hold]") {
    auto& ams = AmsState::instance();
    lv_subject_t* temp = get_printer_state().temperature_state().get_active_extruder_temp_subject();

    // A first init, not the re-entry that every earlier case in the process takes.
    reset_step_baseline();
    const auto observers_up = lv_ll_get_len(&temp->subs_ll);
    ams.deinit_subjects();
    CHECK(lv_ll_get_len(&temp->subs_ll) < observers_up);

    reset_step_baseline();
    CHECK(lv_ll_get_len(&temp->subs_ll) == observers_up);
    ams.set_active_step_operation(StepOperationType::LOAD_FRESH);
    GcodeNarrationRouter router(nullptr, nullptr);
    set_nozzle(508, 0);
    narrate(router, kLoadingLane);
    REQUIRE(narrate(router, kHeatWait) == 0);
    set_nozzle(2200, 2200);
    CHECK(current_step() == 1);

    ams.set_active_step_operation(StepOperationType::LOAD_SWAP);
    ams.set_narration_phase(-1, "");
    set_nozzle(0, 0);
}

TEST_CASE_METHOD(NarratedSidebarFixture,
                 "AMS sidebar: a next_lane AFC left on the loaded lane is no swap",
                 "[ams][afc][narration][stepbar][sidebar][unload_steps]") {
    // Before AFC v1.2.0, CHANGE_TOOL leaves next_lane naming the lane it loaded.
    backend_->feed_afc({{"next_lane", "lane1"}});
    {
        std::lock_guard<std::mutex> lock(AfcTestAccess::mutex(*backend_));
        AfcTestAccess::toolhead_lane(*backend_) = "lane1";
    }
    sync_action(backend_, AmsAction::UNLOADING);
    CHECK(AmsState::instance().get_active_step_operation() == StepOperationType::UNLOAD);
    sync_action(backend_, AmsAction::IDLE);
}
