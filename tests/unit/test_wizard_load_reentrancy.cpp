// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_wizard.h"
#include "ui_wizard_printer_identify.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "app_globals.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "src/ui/wizard/wizard_step_registry.h"
#include "subject_debug_registry.h"
#include "wizard_step.h"
#include "wizard_step_logic.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::wizard::StepId;
using namespace helix;

namespace {

class WizardLoadFixture : public LVGLUITestFixture {
  public:
    WizardLoadFixture() {
        // The WiFi step asks for a WiFi manager; test mode keeps it a mock.
        scoped_config_ = std::make_unique<ScopedRuntimeConfig>();
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;
        wizard_ = ui_wizard_create(test_screen());
        REQUIRE(wizard_ != nullptr);
        content_ = lv_obj_find_by_name(wizard_, "wizard_content");
        REQUIRE(content_ != nullptr);
    }

    int current_step() const {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "current_step");
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }

    void navigate(StepId step) {
        ui_wizard_navigate_to_step(step);
        process_lvgl(80);
    }

    lv_obj_t* wizard_ = nullptr;
    lv_obj_t* content_ = nullptr;
    std::unique_ptr<ScopedRuntimeConfig> scoped_config_;
};

/// Puts back /wizard_completed, which a completion writes.
struct RestoreCompletedFlag {
    helix::Config* cfg = helix::Config::get_instance();
    const bool was = cfg->get<bool>("/wizard_completed", false);
    ~RestoreCompletedFlag() {
        cfg->set<bool>("/wizard_completed", was);
        cfg->set<bool>(cfg->df() + "wizard_completed", was);
    }
};

/// A preset applied this session, which skips the FanSelect page a load leaving
/// PrinterIdentify would redirect past.
struct SessionPreset {
    helix::Config* cfg = helix::Config::get_instance();
    const std::string key = cfg->df() + "preset";
    const std::string prior = cfg->get<std::string>(key, "");
    std::vector<helix::StepSkip> skips;
    SessionPreset() {
        cfg->set<std::string>(key, "drain_reentrancy_preset");
        helix::wizard_mark_preset_applied_this_session();
        skips = helix::wizard::skip_vector(helix::wizard::build_context());
        const auto fan = std::find_if(skips.begin(), skips.end(), [](const helix::StepSkip& s) {
            return s.id == StepId::FanSelect;
        });
        REQUIRE(fan != skips.end());
        REQUIRE(fan->skipped);
    }
    ~SessionPreset() {
        cfg->set<std::string>(key, prior);
        helix::wizard_reset_preset_session_state();
    }
};

int env_iterations(int default_count) {
    if (const char* v = std::getenv("WIZARD_STRESS_ITERATIONS")) {
        try {
            int n = std::stoi(v);
            if (n > 0)
                return n;
        } catch (...) {
        }
    }
    return default_count;
}

class WizardStressFixture : public LVGLUITestFixture {
  public:
    WizardStressFixture() {
        // Step 2 (WiFi) calls get_wifi_manager(), whose backend selection is
        // should_mock_wifi(). Without test_mode the platform probe on a Linux
        // host picks a real backend (wpa_supplicant/NetworkManager), which
        // start_async() hands a worker thread to the process-lifetime
        // singleton. Real hardware is not what this stress case exercises —
        // it drives step transitions — and the worker has no join site inside
        // the case, so the isolation listener counts it as a leaked
        // hv::EventLoopThread (prestonbrown/helixscreen#1531). The mock keeps
        // the case hermetic; production lifecycle (backend joined when the
        // manager is destroyed) is unchanged.
        scoped_config_ = std::make_unique<ScopedRuntimeConfig>();
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;

        wizard_ = ui_wizard_create(test_screen());
        if (!wizard_) {
            spdlog::error("[WizardStressFixture] ui_wizard_create returned null");
            return;
        }
        // Without the XML component tree on disk this test can't drive the
        // real navigation paths. Skip rather than spuriously pass.
        ready_ = (lv_obj_find_by_name(wizard_, "wizard_content") != nullptr);
    }

    ~WizardStressFixture() {
        wizard_ = nullptr;
    }

    void require_ready() {
        if (!ready_)
            SKIP("Wizard XML components not available");
    }

    /// The wizard's internal step index, published by ui_wizard_navigate_to_step().
    /// This is the only external evidence that a navigation actually landed;
    /// the wizard_content container itself outlives every step, so its mere
    /// presence proves nothing.
    int current_step() const {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "current_step");
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }

    /// Children currently parented under the step container. Steady-state
    /// after a settled navigation; a climbing value means a rebuild leaked.
    uint32_t content_child_count() const {
        lv_obj_t* content = lv_obj_find_by_name(wizard_, "wizard_content");
        REQUIRE(content != nullptr);
        return lv_obj_get_child_count(content);
    }

    /// Navigate and assert the wizard reports the step we asked for.
    void navigate_and_verify(helix::wizard::StepId step, int settle_ms) {
        ui_wizard_navigate_to_step(step);
        process_lvgl(settle_ms);
        INFO("requested step " << static_cast<int>(step));
        REQUIRE(current_step() == static_cast<int>(step));
    }

    lv_obj_t* wizard_ = nullptr;
    bool ready_ = false;
    /// Restores the process-global RuntimeConfig (test_mode/use_real_wifi set
    /// in the ctor) whatever way the case exits.
    std::unique_ptr<ScopedRuntimeConfig> scoped_config_;
};

/// The text of the first label under @p obj, or empty.
std::string first_label_text(lv_obj_t* obj) {
    if (lv_obj_check_type(obj, &lv_label_class)) {
        return lv_label_get_text(obj);
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        const std::string text = first_label_text(lv_obj_get_child(obj, static_cast<int32_t>(i)));
        if (!text.empty()) {
            return text;
        }
    }
    return {};
}

} // namespace

// A wizard screen load whose drain runs another load, or the wizard's
// completion, leaves the screen to that work.
//
// Loading a step drains the update queue after cleaning the previous step, so
// queued work can change step or finish the wizard under the load. The load
// that ran last owns the content container; the superseded one must neither
// clean it nor build its own step into it.

TEST_CASE_METHOD(WizardLoadFixture, "wizard: a step change drained by a screen load wins",
                 "[wizard][drain_reentrancy]") {
    navigate(StepId::Wifi);
    const uint32_t wifi_children = lv_obj_get_child_count(content_);
    REQUIRE(wifi_children > 0);
    navigate(StepId::Connection);
    REQUIRE(current_step() == static_cast<int>(StepId::Connection));

    helix::ui::UpdateQueue::instance().queue("test::queued_step_change",
                                             []() { ui_wizard_navigate_to_step(StepId::Wifi); });
    ui_wizard_navigate_to_step(StepId::Connection);
    process_lvgl(80);

    CHECK(current_step() == static_cast<int>(StepId::Wifi));
    CHECK(lv_obj_get_child_count(content_) == wifi_children);
    // The screen on show is the one the last load built.
    CHECK(lv_obj_find_by_name(content_, "wizard_wifi_setup_root") != nullptr);
    CHECK(lv_obj_find_by_name(content_, "wizard_connection_root") == nullptr);
}

TEST_CASE_METHOD(WizardLoadFixture,
                 "wizard: a completion drained by a screen load leaves the content alone",
                 "[wizard][drain_reentrancy]") {
    const bool new_wizard = GENERATE(false, true);
    CAPTURE(new_wizard);
    RestoreCompletedFlag restore;
    navigate(StepId::Wifi);
    const uint32_t wifi_children = lv_obj_get_child_count(content_);
    REQUIRE(wifi_children > 0);
    lv_obj_t* wifi_screen = lv_obj_get_child(content_, 0);
    int wifi_screen_deleted = 0;
    lv_obj_add_event_cb(
        wifi_screen, [](lv_event_t* e) { ++*static_cast<int*>(lv_event_get_user_data(e)); },
        LV_EVENT_DELETE, &wifi_screen_deleted);

    lv_obj_t* fresh = nullptr;
    helix::ui::UpdateQueue::instance().queue("test::queued_completion",
                                             [this, &fresh, new_wizard]() {
                                                 ui_wizard_complete();
                                                 if (new_wizard) {
                                                     fresh = ui_wizard_create(test_screen());
                                                 }
                                             });
    ui_wizard_navigate_to_step(StepId::Connection);

    // The completion condemned the container, which the async tick frees with everything in
    // it; the superseded load neither cleaned it nor built into it.
    CHECK(wifi_screen_deleted == 0);
    CHECK(lv_obj_get_child_count(content_) == wifi_children);
    if (new_wizard) {
        REQUIRE(fresh != nullptr);
        lv_obj_t* fresh_content = lv_obj_find_by_name(fresh, "wizard_content");
        REQUIRE(fresh_content != nullptr);
        CHECK(lv_obj_get_child_count(fresh_content) == 0);
    }
    process_lvgl(80);
    if (!new_wizard) {
        CHECK(wifi_screen_deleted == 1);
    }
}

// Leaving PrinterIdentify decides whether the requested step is now skipped.
// A load run by that load's drain takes over the decision for its own target.
TEST_CASE_METHOD(WizardLoadFixture,
                 "wizard: a step change drained after leaving printer identify keeps the redirect",
                 "[wizard][drain_reentrancy]") {
    navigate(StepId::PrinterIdentify);
    REQUIRE(current_step() == static_cast<int>(StepId::PrinterIdentify));
    SessionPreset preset;
    const auto expected = helix::wizard_next(StepId::FanSelect, preset.skips);
    REQUIRE(expected.has_value());

    helix::ui::UpdateQueue::instance().queue(
        "test::queued_step_change", []() { ui_wizard_navigate_to_step(StepId::FanSelect); });
    ui_wizard_navigate_to_step(StepId::HeaterSelect);
    process_lvgl(80);

    CHECK(current_step() == static_cast<int>(*expected));
}

// A load superseded by a completion leaves the step it cleaned behind for the
// load its drain runs. A wizard created by that drain starts from no step, so
// its first load decides no PrinterIdentify redirect.
TEST_CASE_METHOD(WizardLoadFixture,
                 "wizard: a wizard created in a load's drain starts with no step left behind",
                 "[wizard][drain_reentrancy]") {
    RestoreCompletedFlag restore;
    navigate(StepId::PrinterIdentify);
    REQUIRE(current_step() == static_cast<int>(StepId::PrinterIdentify));
    SessionPreset preset;

    lv_obj_t* fresh = nullptr;
    helix::ui::UpdateQueue::instance().queue("test::complete_then_create", [this, &fresh]() {
        ui_wizard_complete();
        fresh = ui_wizard_create(test_screen());
    });
    ui_wizard_navigate_to_step(StepId::HeaterSelect);
    REQUIRE(fresh != nullptr);

    ui_wizard_navigate_to_step(StepId::FanSelect);
    process_lvgl(80);
    CHECK(current_step() == static_cast<int>(StepId::FanSelect));
}

// Drives ui_wizard_navigate_to_step() through every step, forward and back, to surface
// heap corruption in the step transitions.
//
// Under AddressSanitizer for actionable reports; WIZARD_STRESS_ITERATIONS lengthens a soak.
// Hidden by default ([.ui_integration]) because it needs the XML tree on disk.

TEST_CASE_METHOD(WizardStressFixture, "Wizard stress: full sweep 1..N",
                 "[wizard][stress][.ui_integration]") {
    require_ready();

    // Step 0 (TouchCalibration) is left out: navigate_to_step forwards past it when it is
    // skipped, so it is the one id that may not land where asked.
    const int last_valid = helix::wizard::STEP_COUNT - 1;
    REQUIRE(last_valid >= 3); // Wifi + Connection at minimum, or the sweep is meaningless
    spdlog::info("[wizard-stress] sweep range: 1..{}", last_valid);

    // Settle on the sweep's start point and take the steady-state baseline.
    navigate_and_verify(static_cast<helix::wizard::StepId>(1), 120);
    const uint32_t baseline_children = content_child_count();

    const int iterations = env_iterations(20);
    for (int i = 0; i < iterations; ++i) {
        for (int s = 1; s <= last_valid; ++s) {
            navigate_and_verify(static_cast<helix::wizard::StepId>(s), 60);
        }
        for (int s = last_valid; s >= 1; --s) {
            navigate_and_verify(static_cast<helix::wizard::StepId>(s), 60);
        }
        // Ends where it started, fully settled - same child count as before.
        INFO("sweep " << i);
        REQUIRE(content_child_count() == baseline_children);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a wizard step torn down leaves no name pointing at the subjects it freed",
                 "[wizard][subjects][teardown]") {
    ScopedRuntimeConfig runtime_config;
    get_runtime_config()->test_mode = true;
    ui_wizard_init_subjects();
    for (wizard::Step* step : wizard::steps()) {
        step->init_subjects();
    }

    // Every subject a wizard step published, by the file that published it.
    auto& registry = SubjectDebugRegistry::instance();
    std::vector<std::pair<std::string, lv_subject_t*>> published;
    for (const auto& [name, info] : registry.list_all()) {
        const std::string file = info.file ? info.file : "";
        if (file.find("ui/wizard/ui_wizard_") != std::string::npos &&
            file.find("ui/wizard/ui_wizard.cpp") == std::string::npos) {
            published.emplace_back(name, registry.lookup_by_name(name));
        }
    }
    REQUIRE_FALSE(published.empty());

    // The app's teardown, as a printer switch or shutdown runs it.
    for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
        lv_obj_delete(orphan);
    }
    helix::ui::UpdateQueue::instance().drain_until_empty();

    for (const auto& [name, subject] : published) {
        CAPTURE(name);
        CHECK(registry.lookup(subject) == nullptr);
        CHECK(registry.lookup_by_name(name) != subject);
        CHECK(lv_xml_get_subject(nullptr, name.c_str()) != subject);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a printer switch frees the printer identify step's cached rows",
                 "[wizard][teardown]") {
    ScopedRuntimeConfig runtime_config;
    get_runtime_config()->test_mode = true;
    ui_wizard_init_subjects();

    // Start from a fresh step: an earlier case may have left one with its rows parked.
    for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
        lv_obj_delete(orphan);
    }
    helix::ui::UpdateQueue::instance().drain_until_empty();

    lv_obj_t* sys_layer = lv_layer_sys();
    const uint32_t sys_children_before = lv_obj_get_child_count(sys_layer);

    // A visit builds the rows; leaving the step parks them off-screen for the next visit.
    WizardPrinterIdentifyStep* step = get_wizard_printer_identify_step();
    step->init_subjects();
    lv_obj_t* root = step->create(test_screen());
    REQUIRE(root != nullptr);
    step->cleanup();
    lv_obj_delete(root);
    REQUIRE(lv_obj_get_child_count(sys_layer) > sys_children_before);

    // The app's teardown, as a printer switch runs it.
    for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
        lv_obj_delete(orphan);
    }
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(lv_obj_get_child_count(sys_layer) == sys_children_before);
}

// ui_wizard_create_targeted() runs only the requested steps, for hardware reconfiguration.
// Finishing fires on_complete and clears the subset without setting wizard_completed.

TEST_CASE_METHOD(LVGLUITestFixture, "targeted wizard walks its requested steps and finishes",
                 "[wizard][targeted]") {
    REQUIRE(ui_wizard_active_step_subset().empty());

    const std::vector<StepId> wanted = {StepId::HeaterSelect, StepId::FanSelect, StepId::LedSelect};
    bool completed = false;
    // The first step is navigated to on creation.
    REQUIRE(ui_wizard_create_targeted(test_screen(), wanted, [&]() { completed = true; }) !=
            nullptr);
    REQUIRE(ui_wizard_active_step_subset() == wanted);
    REQUIRE(is_wizard_active());

    auto text = [](const char* name) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        return std::string(lv_subject_get_string(subject));
    };
    auto number = [](const char* name) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    };

    // The subset is the settled total. No cancel callback, so no Back on the first step.
    CHECK(text("wizard_step_text") == "Step 1 of 3");
    CHECK(number("wizard_is_final_step") == 0);
    CHECK(number("wizard_back_visible") == 0);
    CHECK(text("wizard_next_text") == "Next");
    CHECK(text("wizard_skip_text") == "Skip");

    ui_wizard_navigate_to_step(StepId::LedSelect);
    CHECK(text("wizard_step_text") == "Step 3 of 3");
    CHECK(number("wizard_is_final_step") == 1);
    CHECK(text("wizard_next_text") == "Finish");
    CHECK(text("wizard_skip_text") == "Skip for now");

    REQUIRE_FALSE(completed);
    ui_wizard_complete_targeted();
    REQUIRE(completed);
    REQUIRE(ui_wizard_active_step_subset().empty());
    REQUIRE_FALSE(is_wizard_active());
}

// Full-flow (no subset) navigation: the "of N" pair must hide through the
// connection step - where the denominator is still an estimate - and appear
// once the wizard is past it. The lurch this prevents: detection applies a
// preset between steps, and "Step 2 of 6" -> "Step 3 of 3" reads as the wizard
// skipping something (or "1 of 7" -> "2 of 11" growing) while both were honest
// recomputations.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "full-flow wizard hides the step total until the connection settles it",
                 "[1550][wizard]") {
    ui_wizard_init_subjects();

    lv_subject_t* step_text = lv_xml_get_subject(nullptr, "wizard_step_text");
    REQUIRE(step_text != nullptr);
    auto shows_total = [step_text]() {
        return std::string(lv_subject_get_string(step_text)).find(" of ") != std::string::npos;
    };

    // "The connection settles it" means Klipper actually reported hardware —
    // wizard_total_is_settled() requires that signal past Connection, not just
    // position. Seed a heater so PrinterIdentify sees a printer discovery
    // actually completed.
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPIMock api{client, state};
    helix::writable_hardware(api).parse_objects(nlohmann::json::array({"extruder", "heater_bed"}));
    set_moonraker_api(&api);
    // RAII rather than a trailing reset: a failed REQUIRE below would throw and
    // skip it, leaving this process-global pointed at a stack object other
    // wizard tests in the shard then dereference.
    struct ApiGuard {
        ~ApiGuard() {
            set_moonraker_api(nullptr);
        }
    } api_guard;

    // Language and Wifi sit before Connection: total hidden.
    ui_wizard_navigate_to_step(StepId::Language);
    REQUIRE_FALSE(shows_total());
    ui_wizard_navigate_to_step(StepId::Wifi);
    REQUIRE_FALSE(shows_total());

    // Past the connection the printer is discovered and the denominator holds.
    ui_wizard_navigate_to_step(StepId::PrinterIdentify);
    REQUIRE(shows_total());

    // No deinit: other wizard tests in this shard reuse these process-wide
    // subjects, and init_subjects() is idempotent for the next one.
}

// The wizard's footer is the calibration frame's: Back, Skip and the primary
// (Next / Finish), each driven by the wizard's subjects.
TEST_CASE_METHOD(LVGLUITestFixture, "setup wizard footer follows the step's subjects",
                 "[wizard][wizard_frame]") {
    lv_obj_t* root = ui_wizard_create_targeted(test_screen(),
                                               {StepId::HeaterSelect, StepId::FanSelect}, []() {});
    REQUIRE(root != nullptr);

    lv_obj_t* back = lv_obj_find_by_name(root, "btn_back");
    lv_obj_t* skip = lv_obj_find_by_name(root, "btn_skip");
    lv_obj_t* next = lv_obj_find_by_name(root, "btn_next");
    REQUIRE(back != nullptr);
    REQUIRE(skip != nullptr);
    REQUIRE(next != nullptr);
    lv_subject_t* passed = lv_xml_get_subject(nullptr, "connection_test_passed");
    lv_subject_t* show_skip = lv_xml_get_subject(nullptr, "wizard_show_skip");
    lv_subject_t* nav = lv_xml_get_subject(nullptr, "nav_buttons_enabled");
    REQUIRE(passed != nullptr);
    REQUIRE(show_skip != nullptr);
    REQUIRE(nav != nullptr);

    // First step, no cancel callback: no Back; Next, not Skip.
    lv_subject_set_int(passed, 1);
    lv_subject_set_int(show_skip, 0);
    process_lvgl(10);
    CHECK(lv_obj_is_hidden(back));
    CHECK(lv_obj_is_hidden(skip));
    CHECK_FALSE(lv_obj_is_hidden(next));
    CHECK(first_label_text(next) == "Next");
    CHECK_FALSE(lv_obj_has_state(next, LV_STATE_DISABLED));

    // The step's verdict gates Next.
    lv_subject_set_int(passed, 0);
    process_lvgl(10);
    CHECK(lv_obj_has_state(next, LV_STATE_DISABLED));
    lv_subject_set_int(passed, 1);

    // The wizard runs before Moonraker is up: an unreachable printer does not.
    const int nav_was = lv_subject_get_int(nav);
    lv_subject_set_int(nav, 0);
    process_lvgl(10);
    CHECK_FALSE(lv_obj_has_state(next, LV_STATE_DISABLED));
    lv_subject_set_int(nav, nav_was);

    // A step offering its own action shows Skip in Next's place.
    lv_subject_set_int(show_skip, 1);
    process_lvgl(10);
    CHECK(lv_obj_is_hidden(next));
    CHECK_FALSE(lv_obj_is_hidden(skip));
    CHECK(first_label_text(skip) == "Skip");
    lv_subject_set_int(show_skip, 0);

    // Last step: Back, and Finish / Skip for now.
    ui_wizard_navigate_to_step(StepId::FanSelect);
    lv_subject_set_int(passed, 1);
    process_lvgl(10);
    CHECK_FALSE(lv_obj_is_hidden(back));
    CHECK(first_label_text(back) == "Back");
    CHECK(first_label_text(next) == "Finish");
    lv_subject_set_int(show_skip, 1);
    process_lvgl(10);
    CHECK(first_label_text(skip) == "Skip for now");
    lv_subject_set_int(show_skip, 0);

    ui_wizard_complete_targeted();
}
