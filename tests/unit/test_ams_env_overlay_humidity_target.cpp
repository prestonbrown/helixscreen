// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @brief The dryer page's fields: the optional humidity target and which start command
 *        it sends (prestonbrown/helixscreen#1755), and, while a cycle runs, showing it
 *        and applying an edit in place or, after a confirmation, by restarting.
 */

#include "ui_ams_dryer_entry.h"
#include "ui_ams_environment_overlay.h"
#include "ui_ams_zone_overview_overlay.h"
#include "ui_component_keypad.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_panel_ams.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/modal_answer.h"
#include "ams_backend_mock.h"
#include "ams_dryer.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "input_settings_manager.h"
#include "input_settings_test_helpers.h"
#include "settings_manager.h"
#include "standalone_dryer.h"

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

/// A dryer-equipped mock that records which start command the overlay chose instead
/// of running the simulated cycle.
class RecordingDryerMock : public AmsBackendMock {
  public:
    struct Start {
        std::optional<float> humidity_pct;
        int duration_min = 0;
    };

    explicit RecordingDryerMock(bool humidity_target,
                                std::optional<float> default_humidity = std::nullopt,
                                std::optional<std::vector<DryingPreset>> presets = std::nullopt)
        : presets_(std::move(presets)) {
        set_dryer_enabled(true);
        set_dryer_humidity_target(humidity_target);
        set_dryer_default_humidity(default_humidity);
    }

    AmsError start_drying(float, int duration_min, int, int) override {
        starts.push_back({std::nullopt, duration_min});
        return AmsErrorHelper::success();
    }

    AmsError start_drying_to_humidity(float, int duration_min, float humidity_pct, int,
                                      int) override {
        starts.push_back({humidity_pct, duration_min});
        return AmsErrorHelper::success();
    }

    [[nodiscard]] std::vector<DryingPreset> get_drying_presets() const override {
        return presets_ ? *presets_ : AmsBackendMock::get_drying_presets();
    }

    std::vector<Start> starts;

  private:
    std::optional<std::vector<DryingPreset>> presets_;
};

void reset_overlay_singleton() {
    while (NavigationManager::instance().has_open_overlays()) {
        NavigationManager::instance().go_back();
        helix::ui::UpdateQueue::instance().drain();
    }
    helix::ui::destroy_static_panels();
    helix::ui::UpdateQueue::instance().drain();
}

/// The zone the overlay is shown on: unit 0, dryer straight from the backend.
EnvironmentZone dryer_zone(const AmsBackend& backend) {
    EnvironmentZone zone;
    zone.id = "unit0";
    zone.unit_index = 0;
    zone.gates = {0, 1, 2, 3};
    zone.dryer = dryer_info(backend, 0);
    return zone;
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

RecordingDryerMock*
show_overlay_with(bool humidity_target, std::optional<float> default_humidity = std::nullopt,
                  std::optional<std::vector<DryingPreset>> presets = std::nullopt) {
    auto backend =
        std::make_unique<RecordingDryerMock>(humidity_target, default_humidity, std::move(presets));
    auto* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));
    get_ams_environment_overlay().show_zone(lv_screen_active(), {dryer_zone(*raw)}, 0, false);
    helix::ui::UpdateQueue::instance().drain();
    return raw;
}

/// The overlay on a screen with a working numeric keypad.
struct DryerKeypadFixture : LVGLUITestFixture {
    DryerKeypadFixture() {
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

    ~DryerKeypadFixture() override {
        ModalStack::instance().clear();
        NavigationManager::instance().shutdown();
        reset_overlay_singleton();
        AmsState::instance().set_backend(nullptr);
        helix_test::reset_input_settings_to_defaults();
    }

    lv_obj_t* open_keypad(const char* input) {
        lv_obj_send_event(find_widget(input), LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_t* keypad = find_widget("keypad_panel");
        lv_obj_update_layout(keypad);
        return keypad;
    }

    void press(lv_obj_t* keypad, const char* key) {
        lv_obj_t* k = lv_obj_find_by_name(keypad, key);
        REQUIRE(k != nullptr);
        lv_obj_send_event(k, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    void confirm() {
        lv_event_cb_t cb = lv_xml_get_event_cb(nullptr, "on_keypad_confirm");
        REQUIRE(cb != nullptr);
        cb(nullptr);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(600);
        helix::ui::UpdateQueue::instance().drain();
    }
};

void press_start() {
    lv_obj_send_event(find_widget("btn_start"), LV_EVENT_CLICKED, nullptr);
}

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

std::string input_text(const char* name) {
    return lv_textarea_get_text(find_widget(name));
}

/// The page over a running cycle, on a screen with a working numeric keypad.
struct RunningCycleFixture : DryerKeypadFixture {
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
        lv_obj_t* keypad = open_keypad(input);
        for (const char* key : keys) {
            press(keypad, key);
        }
        confirm();
    }

    /// Type 55 into the temperature field; the keypad's first key replaces its value.
    void type_temp_55() {
        type("temp_input", {"btn_5", "btn_5"});
    }

    void refresh() {
        get_ams_environment_overlay().refresh();
        helix::ui::UpdateQueue::instance().drain();
    }

    void press_apply() {
        lv_obj_t* apply = find_widget("btn_apply_cycle");
        REQUIRE_FALSE(lv_obj_is_hidden(apply));
        lv_obj_send_event(apply, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "The humidity target field shows only where a dryer takes one, and sends it",
                 "[ams][dryer][dryer_humidity][overlay]") {
    struct Row {
        const char* name;
        bool takes_target;
        const char* typed;
        std::optional<float> sent;
    };
    const Row rows[] = {
        // Text left in the hidden field still sends the plain temp + time start.
        {"a dryer that takes none", false, "20", std::nullopt},
        {"blank", true, "", std::nullopt},
        {"a value", true, "18", 18.0f},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        reset_overlay_singleton();
        auto* backend = show_overlay_with(row.takes_target);

        CHECK(subject_int("ams_env_overlay_humidity_target_visible") == row.takes_target);
        CHECK(lv_obj_is_hidden(find_widget("humidity_target_column")) != row.takes_target);
        CHECK_FALSE(lv_obj_is_hidden(find_widget("duration_input")));
        lv_obj_t* input = find_widget("humidity_target_input");
        CHECK(std::string(lv_textarea_get_text(input)).empty());

        lv_textarea_set_text(input, row.typed);
        press_start();
        REQUIRE(backend->starts.size() == 1);
        CHECK(backend->starts[0].humidity_pct == row.sent);
    }
    reset_overlay_singleton();
}

TEST_CASE_METHOD(XMLTestFixture, "A humidity target applies to one start, not the next open",
                 "[ams][dryer][dryer_humidity][overlay]") {
    reset_overlay_singleton();
    auto* backend = show_overlay_with(true);

    lv_obj_t* input = find_widget("humidity_target_input");
    lv_textarea_set_text(input, "18");
    NavigationManager::instance().go_back();
    helix::ui::UpdateQueue::instance().drain();

    get_ams_environment_overlay().show_zone(lv_screen_active(), {dryer_zone(*backend)}, 0, false);
    helix::ui::UpdateQueue::instance().drain();

    // The same widget, so a blank field is the reopen clearing it, not a rebuild.
    REQUIRE(find_widget("humidity_target_input") == input);
    CHECK(std::string(lv_textarea_get_text(input)).empty());
    press_start();
    REQUIRE(backend->starts.size() == 1);
    CHECK_FALSE(backend->starts[0].humidity_pct);

    reset_overlay_singleton();
}

TEST_CASE_METHOD(DryerKeypadFixture, "The duration keypad takes a fraction of an hour",
                 "[ams][dryer][overlay]") {
    auto* backend = show_overlay_with(false);

    lv_obj_t* keypad = open_keypad("duration_input");
    press(keypad, "btn_1");
    press(keypad, "btn_dot");
    press(keypad, "btn_5");
    confirm();

    CHECK(std::string(lv_textarea_get_text(find_widget("duration_input"))) == "1.5");
    press_start();
    REQUIRE(backend->starts.size() == 1);
    CHECK(backend->starts[0].duration_min == 90);
}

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

TEST_CASE_METHOD(RunningCycleFixture, "A finished cycle's humidity target is not the next start's",
                 "[ams][dryer][overlay][dryer_cycle]") {
    auto* backend = show(false, false, false);
    backend->humidity_capable = true;
    backend->humidity_target = 15.0f;
    refresh();
    REQUIRE(input_text("humidity_target_input") == "15");

    backend->active = false;
    backend->humidity_target.reset();
    refresh();
    CHECK(input_text("humidity_target_input").empty());
}

TEST_CASE_METHOD(RunningCycleFixture, "A cycle that starts while the page is open fills the fields",
                 "[ams][dryer][overlay][dryer_cycle]") {
    auto* backend = show(false, false, false);
    backend->active = false;
    refresh();
    lv_textarea_set_text(find_widget("temp_input"), "60");

    backend->active = true;
    backend->target_c = 50.0f;
    refresh();

    CHECK(input_text("temp_input") == "50");
    CHECK(input_text("duration_input") == "2.5");
}

TEST_CASE_METHOD(RunningCycleFixture,
                 "Apply restarts the cycle with the edited values, once confirmed",
                 "[ams][dryer][overlay][dryer_cycle]") {
    auto* backend = show(false, false, false);
    type_temp_55();
    REQUIRE(input_text("temp_input") == "55");
    CHECK(subject_int("ams_env_overlay_cycle_edited") == 1);

    // A refresh while the user edits leaves the edit standing.
    refresh();
    CHECK(input_text("temp_input") == "55");

    // This dryer cannot change a running cycle, so nothing is sent until the user
    // agrees to the restart.
    press_apply();
    helix::test::answer_top_modal("btn_secondary");
    CHECK(backend->stops == 0);
    CHECK(backend->starts.empty());

    press_apply();
    helix::test::answer_top_modal("btn_primary");
    CHECK(backend->stops == 1);
    REQUIRE(backend->starts.size() == 1);
    CHECK(backend->starts[0].temp_c == 55.0f);
    // The duration was not edited: the restart runs for what was left.
    CHECK(backend->starts[0].duration_min == 150);
    CHECK(subject_int("ams_env_overlay_cycle_edited") == 0);
}

TEST_CASE_METHOD(RunningCycleFixture, "A dryer that retargets a running cycle applies in place",
                 "[ams][dryer][overlay][dryer_cycle]") {
    // The cycle's own humidity target in its field does not force a restart.
    const bool humidity = GENERATE(false, true);
    CAPTURE(humidity);
    auto* backend = show(true, false, true);
    if (humidity) {
        backend->humidity_capable = true;
        backend->humidity_target = 15.0f;
        refresh();
        REQUIRE(input_text("humidity_target_input") == "15");
    }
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

namespace {

/// A filament system that reports no environment zone, as an IFS does.
class NoZoneMock : public AmsBackendMock {
  public:
    NoZoneMock() : AmsBackendMock(4) {}
    std::vector<printer::EnvironmentZone> get_environment_zones(int) const override {
        return {};
    }
};

constexpr const char* kOwner = "plugin:entry-test";

struct EntryRig {
    EntryRig() {
        AmsState::instance().deinit_subjects();
        standalone_dryer::StandaloneDryerRegistry::instance().init_subjects();
    }
    ~EntryRig() {
        auto& registry = standalone_dryer::StandaloneDryerRegistry::instance();
        registry.remove_owner(kOwner);
        registry.deinit_subjects();
        AmsState::instance().set_backend(nullptr);
    }

    void install(std::unique_ptr<AmsBackendMock> backend) {
        REQUIRE(backend->start().success());
        AmsState::instance().set_backend(std::move(backend));
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();
        ams_dryer_entry_init_subjects();
    }

    static void add_dryer(const char* id = "dryer") {
        standalone_dryer::DryerSpec spec;
        spec.id = id;
        spec.name = "Test dryer";
        spec.limits = {45.0f, 85.0f, 60, 2880};
        spec.zones = {{"a", "Chamber A"}};
        standalone_dryer::DryerControl control;
        control.start = [](const std::string&, int, int) { return AmsErrorHelper::success(); };
        control.stop = [](const std::string&) { return AmsErrorHelper::success(); };
        REQUIRE(standalone_dryer::StandaloneDryerRegistry::instance()
                    .add_dryer(kOwner, std::move(spec), std::move(control))
                    .empty());
        helix::ui::UpdateQueue::instance().drain();
    }

    static int visible() {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, "ams_dryer_entry_visible");
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    }
};

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "dryer entry: shown only for a dryer beside a system with no box of its own",
                 "[ams][dryer_entry]") {
    EntryRig rig;
    rig.install(std::make_unique<NoZoneMock>());
    CHECK(EntryRig::visible() == 0);

    EntryRig::add_dryer();
    CHECK(EntryRig::visible() == 1);

    standalone_dryer::StandaloneDryerRegistry::instance().remove_owner(kOwner);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(EntryRig::visible() == 0);

    EntryRig::add_dryer();
    REQUIRE(EntryRig::visible() == 1);

    // The filament system turns out to have a box of its own: the entry steps aside.
    auto boxed = std::make_unique<AmsBackendMock>(6);
    boxed->set_unit_layout({4, 2});
    boxed->set_environment_mode("capped");
    REQUIRE(boxed->start().success());
    AmsState::instance().set_backend(std::move(boxed));
    AmsState::instance().sync_from_backend();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(EntryRig::visible() == 0);
}

TEST_CASE_METHOD(XMLTestFixture, "dryer entry: a tap on the panel's entry opens the dryers",
                 "[ams][dryer_entry]") {
    EntryRig rig;
    rig.install(std::make_unique<NoZoneMock>());
    EntryRig::add_dryer();

    ensure_ams_widgets_registered();
    AmsPanel panel(state(), &api());
    panel.init_subjects();
    lv_obj_t* panel_obj =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
    REQUIRE(panel_obj != nullptr);
    panel.setup(panel_obj, test_screen());
    panel.on_activate();
    process_lvgl(50);

    lv_obj_t* entry = lv_obj_find_by_name(panel_obj, "standalone_dryers_entry");
    REQUIRE(entry != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(panel_obj, "standalone_dryers_row")));

    auto close_overlays = [] {
        while (NavigationManager::instance().has_open_overlays()) {
            NavigationManager::instance().go_back();
            helix::ui::UpdateQueue::instance().drain();
        }
    };

    // One dryer: its own box screen.
    lv_obj_send_event(entry, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(NavigationManager::instance().is_panel_on_top(get_ams_environment_overlay().get_root()));
    close_overlays();

    // Two dryers: the list of every box.
    EntryRig::add_dryer("second");
    lv_obj_send_event(entry, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(
        NavigationManager::instance().is_panel_on_top(get_ams_zone_overview_overlay().get_root()));
    close_overlays();

    panel.on_deactivate(DeactivateReason::NavigateAway);
    panel.clear_panel_reference();
    lv_obj_delete(panel_obj);
    helix::ui::destroy_static_panels();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(10);
}
