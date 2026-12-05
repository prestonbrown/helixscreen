// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_env_overlay_running_cycle.cpp
 * @brief The dryer page while a cycle runs: the fields show the cycle, stay editable,
 *        and Apply sends an edit in place or, after a confirmation, by restarting.
 */

#include "ui_ams_environment_overlay.h"
#include "ui_component_keypad.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/modal_answer.h"
#include "ams_backend_mock.h"
#include "ams_dryer.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "input_settings_test_helpers.h"
#include "settings_manager.h"

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;
using namespace helix::ui;

namespace {

/// A dryer whose cycle is running at 45°C with 2.5 hours left of 4, recording every
/// command the page sends instead of simulating one.
class RunningCycleMock : public AmsBackendMock {
  public:
    struct Start {
        float temp_c = 0.0f;
        int duration_min = 0;
    };

    RunningCycleMock(bool live_temp, bool live_duration, bool update_supported)
        : live_temp_(live_temp), live_duration_(live_duration),
          update_supported_(update_supported) {
        set_dryer_enabled(true);
    }

    [[nodiscard]] DryerInfo get_dryer_info(int unit) const override {
        DryerInfo d = AmsBackendMock::get_dryer_info(unit);
        d.active = active;
        d.current_temp_c = 41.0f;
        d.target_temp_c = target_c;
        d.duration_min = duration_min;
        d.remaining_min = remaining_min;
        d.cycle_humidity_target = humidity_target;
        d.supports_humidity_target = humidity_capable;
        d.supports_live_temp = live_temp_;
        d.supports_live_duration = live_duration_;
        return d;
    }

    AmsError start_drying_request(const DryingRequest& request) override {
        starts.push_back({request.temp_c, request.duration_min});
        active = true;
        target_c = request.temp_c;
        return AmsErrorHelper::success();
    }

    AmsError stop_drying_gates(int, const std::vector<int>&) override {
        ++stops;
        active = false;
        return AmsErrorHelper::success();
    }

    AmsError update_drying(float temp_c, int duration_min, int, int) override {
        if (!update_supported_) {
            return AmsErrorHelper::not_supported("Dryer");
        }
        updates.push_back({temp_c, duration_min});
        if (temp_c >= 0.0f) {
            target_c = temp_c;
        }
        return AmsErrorHelper::success();
    }

    bool active = true;
    float target_c = 45.0f;
    int duration_min = 240;
    int remaining_min = 150;
    std::optional<float> humidity_target;
    bool humidity_capable = false;
    std::vector<Start> starts;
    std::vector<Start> updates;
    int stops = 0;

  private:
    bool live_temp_;
    bool live_duration_;
    bool update_supported_;
};

void reset_overlay_singleton() {
    while (NavigationManager::instance().has_open_overlays()) {
        NavigationManager::instance().go_back();
        helix::ui::UpdateQueue::instance().drain();
    }
    helix::ui::destroy_static_panels();
    helix::ui::UpdateQueue::instance().drain();
}

lv_obj_t* find_widget(const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(lv_screen_active(), name);
    REQUIRE(obj != nullptr);
    return obj;
}

int subject_int(const char* name) {
    lv_subject_t* subj = lv_xml_get_subject(nullptr, name);
    REQUIRE(subj != nullptr);
    return lv_subject_get_int(subj);
}

std::string input_text(const char* name) {
    return lv_textarea_get_text(find_widget(name));
}

/// The page over a running cycle, on a screen with a working numeric keypad.
struct RunningCycleFixture : LVGLUITestFixture {
    RunningCycleFixture() {
        SettingsManager::instance().init_subjects();
        helix_test::reset_input_settings_to_defaults();
        reset_overlay_singleton();
        std::array<lv_obj_t*, kUiPanelCount> panels{};
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
        ui_keypad_init(lv_screen_active());
    }

    ~RunningCycleFixture() override {
        ModalStack::instance().clear();
        NavigationManager::instance().shutdown();
        reset_overlay_singleton();
        AmsState::instance().set_backend(nullptr);
        helix_test::reset_input_settings_to_defaults();
    }

    RunningCycleMock* show(bool live_temp, bool live_duration, bool update_supported) {
        auto backend =
            std::make_unique<RunningCycleMock>(live_temp, live_duration, update_supported);
        auto* raw = backend.get();
        AmsState::instance().set_backend(std::move(backend));
        // The backend's own zones, so a refresh re-reads the cycle by zone id as the
        // app's does.
        auto zones = raw->get_environment_zones(0);
        REQUIRE_FALSE(zones.empty());
        get_ams_environment_overlay().show_zone(lv_screen_active(), std::move(zones), 0, false, 0);
        helix::ui::UpdateQueue::instance().drain();
        return raw;
    }

    /// Type @p keys into @p input through the keypad, the way a finger does.
    void type(const char* input, std::initializer_list<const char*> keys) {
        lv_obj_send_event(find_widget(input), LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_t* keypad = find_widget("keypad_panel");
        lv_obj_update_layout(keypad);
        for (const char* key : keys) {
            lv_obj_t* k = lv_obj_find_by_name(keypad, key);
            REQUIRE(k != nullptr);
            lv_obj_send_event(k, LV_EVENT_CLICKED, nullptr);
            helix::ui::UpdateQueue::instance().drain();
        }
        lv_event_cb_t cb = lv_xml_get_event_cb(nullptr, "on_keypad_confirm");
        REQUIRE(cb != nullptr);
        cb(nullptr);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(600);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Type 55 into the temperature field; the keypad's first key replaces its value.
    void type_temp_55() {
        type("temp_input", {"btn_5", "btn_5"});
    }

    void press_apply() {
        lv_obj_t* apply = find_widget("btn_apply_cycle");
        REQUIRE_FALSE(lv_obj_is_hidden(apply));
        lv_obj_send_event(apply, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(RunningCycleFixture, "The dryer fields show the cycle that is running",
                 "[ams][dryer][overlay][dryer_cycle]") {
    auto* backend = show(false, false, false);

    CHECK(input_text("temp_input") == "45");
    // The time the cycle has left, not the session it started with.
    CHECK(input_text("duration_input") == "2.5");
    lv_subject_t* hours = lv_xml_get_subject(nullptr, "ams_env_overlay_hours_label");
    REQUIRE(hours != nullptr);
    CHECK(std::string(lv_subject_get_string(hours)) == lv_tr("Hours left"));

    // The preset that runs at the cycle's temperature is the one the list shows.
    const auto presets = backend->get_drying_presets();
    const int selected = subject_int("ams_env_overlay_preset_selected");
    REQUIRE(selected >= 0);
    REQUIRE(selected < static_cast<int>(presets.size()));
    CHECK(presets[static_cast<size_t>(selected)].temp_c == 45.0f);

    // Nothing edited: no Apply, and the fields stay editable.
    CHECK(subject_int("ams_env_overlay_cycle_edited") == 0);
    CHECK(lv_obj_is_hidden(find_widget("btn_apply_cycle")));
    CHECK_FALSE(lv_obj_has_state(find_widget("temp_input"), LV_STATE_DISABLED));
}

TEST_CASE_METHOD(RunningCycleFixture,
                 "The dryer fields show only what is known of a cycle started elsewhere",
                 "[ams][dryer][overlay][dryer_cycle]") {
    auto* backend = show(false, false, false);
    REQUIRE(input_text("duration_input") == "2.5");

    // The dryer names the cycle's humidity target but not its length.
    backend->duration_min = 0;
    backend->remaining_min = 0;
    backend->humidity_target = 15.0f;
    get_ams_environment_overlay().refresh();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(input_text("temp_input") == "45");
    CHECK(input_text("duration_input").empty());
    CHECK(input_text("humidity_target_input") == "15");
}

TEST_CASE_METHOD(RunningCycleFixture,
                 "A restart with no known time left is refused before anything stops",
                 "[ams][dryer][overlay][dryer_cycle]") {
    auto* backend = show(false, false, false);
    backend->duration_min = 0;
    backend->remaining_min = 0;
    get_ams_environment_overlay().refresh();
    helix::ui::UpdateQueue::instance().drain();
    type_temp_55();
    press_apply();
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(backend->stops == 0);
    CHECK(backend->starts.empty());
}

TEST_CASE_METHOD(RunningCycleFixture, "A finished cycle's humidity target is not the next start's",
                 "[ams][dryer][overlay][dryer_cycle]") {
    auto* backend = show(false, false, false);
    backend->humidity_capable = true;
    backend->humidity_target = 15.0f;
    get_ams_environment_overlay().refresh();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(input_text("humidity_target_input") == "15");

    backend->active = false;
    backend->humidity_target.reset();
    get_ams_environment_overlay().refresh();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(input_text("humidity_target_input").empty());
}

TEST_CASE_METHOD(RunningCycleFixture, "A cycle that starts while the page is open fills the fields",
                 "[ams][dryer][overlay][dryer_cycle]") {
    auto* backend = show(false, false, false);
    backend->active = false;
    get_ams_environment_overlay().refresh();
    helix::ui::UpdateQueue::instance().drain();
    lv_textarea_set_text(find_widget("temp_input"), "60");

    backend->active = true;
    backend->target_c = 50.0f;
    get_ams_environment_overlay().refresh();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(input_text("temp_input") == "50");
    CHECK(input_text("duration_input") == "2.5");
}

TEST_CASE_METHOD(RunningCycleFixture, "Apply restarts the cycle with the edited values",
                 "[ams][dryer][overlay][dryer_cycle]") {
    auto* backend = show(false, false, false);
    type_temp_55();
    REQUIRE(input_text("temp_input") == "55");
    CHECK(subject_int("ams_env_overlay_cycle_edited") == 1);

    // A refresh while the user edits leaves the edit standing.
    get_ams_environment_overlay().refresh();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(input_text("temp_input") == "55");

    press_apply();
    // This dryer cannot change a running cycle, so nothing is sent until the user
    // agrees to the restart.
    CHECK(backend->stops == 0);
    CHECK(backend->starts.empty());
    helix::test::answer_top_modal("btn_primary");

    CHECK(backend->stops == 1);
    REQUIRE(backend->starts.size() == 1);
    CHECK(backend->starts[0].temp_c == 55.0f);
    // The duration was not edited: the restart runs for what was left.
    CHECK(backend->starts[0].duration_min == 150);
    CHECK(subject_int("ams_env_overlay_cycle_edited") == 0);
}

TEST_CASE_METHOD(RunningCycleFixture, "Cancelling the restart leaves the cycle running",
                 "[ams][dryer][overlay][dryer_cycle]") {
    auto* backend = show(false, false, false);
    type_temp_55();
    press_apply();
    helix::test::answer_top_modal("btn_secondary");
    CHECK(backend->stops == 0);
    CHECK(backend->starts.empty());
}

TEST_CASE_METHOD(RunningCycleFixture, "A dryer that retargets a running cycle applies in place",
                 "[ams][dryer][overlay][dryer_cycle]") {
    auto* backend = show(true, false, true);
    type_temp_55();
    press_apply();

    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(backend->stops == 0);
    CHECK(backend->starts.empty());
    REQUIRE(backend->updates.size() == 1);
    CHECK(backend->updates[0].temp_c == 55.0f);
    // The clock was not edited, so it is left alone.
    CHECK(backend->updates[0].duration_min == -1);
}

TEST_CASE_METHOD(RunningCycleFixture,
                 "The cycle's own humidity target in its field does not force a restart",
                 "[ams][dryer][overlay][dryer_cycle]") {
    auto* backend = show(true, false, true);
    backend->humidity_capable = true;
    backend->humidity_target = 15.0f;
    get_ams_environment_overlay().refresh();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(input_text("humidity_target_input") == "15");

    type_temp_55();
    press_apply();
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(backend->starts.empty());
    REQUIRE(backend->updates.size() == 1);
    CHECK(backend->updates[0].temp_c == 55.0f);
}

TEST_CASE_METHOD(RunningCycleFixture,
                 "A duration edit on a dryer that cannot move its clock asks to restart",
                 "[ams][dryer][overlay][dryer_cycle]") {
    auto* backend = show(true, false, true);
    type("duration_input", {"btn_3"});
    REQUIRE(input_text("duration_input") == "3");
    press_apply();

    CHECK(backend->updates.empty());
    helix::test::answer_top_modal("btn_primary");
    REQUIRE(backend->starts.size() == 1);
    CHECK(backend->starts[0].temp_c == 45.0f);
    CHECK(backend->starts[0].duration_min == 180);
}

TEST_CASE_METHOD(RunningCycleFixture, "A unit shown by its logo dries without a halo",
                 "[ams][dryer][overlay][dryer_halo]") {
    auto& display = DisplaySettingsManager::instance();
    const bool prev_animations = display.get_animations_enabled();
    display.set_animations_enabled(true);
    show(false, false, false);
    // The mock unit has no drawing: the page shows its logo while a cycle runs.
    REQUIRE(subject_int("ams_env_overlay_unit_art_visible") == 0);
    REQUIRE(subject_int("ams_env_overlay_unit_logo_visible") == 1);
    REQUIRE(subject_int("ams_env_overlay_drying_active") == 1);

    CHECK_FALSE(get_ams_environment_overlay().dryer_halo().animating());
    CHECK(get_ams_environment_overlay().dryer_halo().opacity() == LV_OPA_TRANSP);
    CHECK(lv_obj_is_hidden(find_widget("dryer_halo")));
    display.set_animations_enabled(prev_animations);
}
