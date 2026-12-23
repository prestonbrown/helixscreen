// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_button.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_panel_bed_mesh.h"
#include "ui_panel_controls.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/controls_panel_test_access.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/process_async_timers.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix/ui/text_metrics.h"
#include "home_macro_run.h"
#include "led/led_controller.h"
#include "lvgl.h"
#include "macro_param_cache.h"
#include "macro_param_defaults.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "print_control_view.h"
#include "printer_discovery.h"
#include "printer_fan_state.h"
#include "printer_state.h"
#include "safety_settings_manager.h"
#include "src/ui/panel_widgets/control_buttons_widget.h"
#include "standard_macros.h"

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ui::ControlsPanelTestAccess;

namespace {

/// A QuickActionText whose fields are distinguishable but otherwise uninteresting.
ControlsPanelTestAccess::QuickActionText probe_text() {
    return {"started", "completed", "guard timed out", "rpc timed out", "failed: {}"};
}

void drain() {
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "Quick action refuses to dispatch with no API",
                 "[controls][quick_action]") {
    ControlsPanel panel(state(), nullptr);

    bool dispatched = false;
    ControlsPanelTestAccess::run_quick_action(
        panel, 1000, probe_text(),
        [&dispatched](IMoonrakerAPI::SuccessCallback, IMoonrakerAPI::ErrorCallback) {
            dispatched = true;
        });

    REQUIRE_FALSE(dispatched);
    // The guard must stay clear, or the button is dead until the timeout fires.
    REQUIRE_FALSE(ControlsPanelTestAccess::guard_active(panel));
}

TEST_CASE_METHOD(XMLTestFixture, "Quick action releases the guard on either outcome",
                 "[controls][quick_action]") {
    const bool succeeds = GENERATE(true, false);
    CAPTURE(succeeds);
    ControlsPanel panel(state(), &api());

    ControlsPanelTestAccess::run_quick_action(
        panel, 1000, probe_text(),
        [succeeds](IMoonrakerAPI::SuccessCallback ok, IMoonrakerAPI::ErrorCallback err) {
            if (succeeds) {
                ok();
            } else {
                err(MoonrakerError::validation_error("test", "boom"));
            }
        });
    drain();

    REQUIRE_FALSE(ControlsPanelTestAccess::guard_active(panel));
}

TEST_CASE_METHOD(XMLTestFixture,
                 "Nozzle offset calibration releases the guard when its macro has gone",
                 "[controls][quick_action][nozzle_offset_cal]") {
    ControlsPanel panel(state(), &api());
    StandardMacros::instance().set_macro(StandardMacroSlot::NozzleOffsetCal, "");

    ControlsPanelTestAccess::run_nozzle_offset_cal(panel);
    drain();

    REQUIRE_FALSE(ControlsPanelTestAccess::guard_active(panel));
}

namespace {

/// True when the mock client ran a script containing @p needle.
bool script_sent_containing(const MoonrakerClientMock& client, const std::string& needle) {
    for (const auto& script : client.gcode_script_history()) {
        if (script.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// A ControlsPanel built the way production builds it (XML object, setup,
/// activate), running against a mock client so the dispatched gcode is
/// observable. The macro slot must be configured before build_and_activate():
/// refresh_macro_buttons() reads it during setup().
class QuickButtonMacroFixture : public LVGLUITestFixture {
  public:
    MoonrakerClientMock mock_client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI mock_api{mock_client, state()};
    ControlsPanel panel{state(), &mock_api};
    lv_obj_t* panel_obj = nullptr;

    QuickButtonMacroFixture() {
        state().init_subjects(false);
        state().set_klippy_state_sync(helix::KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        helix::SafetySettingsManager::instance().set_macro_require_confirmation(false);
    }

    ~QuickButtonMacroFixture() override {
        if (panel_obj) {
            panel.on_deactivate(DeactivateReason::NavigateAway);
            lv_obj_delete(panel_obj);
            panel_obj = nullptr;
        }
        helix::ui::UpdateQueue::instance().drain();
        helix::SafetySettingsManager::instance().set_macro_require_confirmation(true);
        StandardMacros::instance().reset();
        helix::MacroParamCache::instance().clear();
        mock_client.disconnect();
    }

    void build_and_activate() {
        panel.init_subjects();
        panel_obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "controls_panel", nullptr));
        REQUIRE(panel_obj != nullptr);
        panel.setup(panel_obj, test_screen());
        lv_obj_update_layout(test_screen());
        process_lvgl(20);
        panel.on_activate();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    /// Point quick button 1 at a macro that declares TEMP.
    void configure_macro(const char* name) {
        nlohmann::json config;
        config[std::string("gcode_macro ") + name]["gcode"] =
            "{% set TEMP = params.TEMP|default(200)|int %}\nG1 E10";
        helix::MacroParamCache::instance().populate_from_configfile(config, {name});
        REQUIRE(helix::MacroParamCache::instance().get(name).knowledge ==
                helix::MacroParamKnowledge::KNOWN_PARAMS);

        StandardMacros::instance().reset();
        StandardMacros::instance().set_macro(StandardMacroSlot::CleanNozzle, name);
    }
};

} // namespace

// The quick button raises no param modal, so a saved ask-off record is what the
// run sends; without one the macro runs bare.
TEST_CASE_METHOD(QuickButtonMacroFixture,
                 "Quick button runs a macro with its saved parameter defaults, if any",
                 "[controls][quick_action][macro]") {
    const bool saved = GENERATE(true, false);
    CAPTURE(saved);
    configure_macro("MY_MACRO");
    if (saved) {
        helix::MacroParamDefaultRecord record;
        record.values = {{"TEMP", "210"}};
        record.ask_for_params = false;
        helix::MacroParamDefaults::instance().set("MY_MACRO", record);
    }
    build_and_activate();

    ControlsPanelTestAccess::execute_macro(panel, 0);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(script_sent_containing(mock_client, "MY_MACRO"));
    CHECK(script_sent_containing(mock_client, "MY_MACRO TEMP=210") == saved);
    CHECK(script_sent_containing(mock_client, "MY_MACRO TEMP") == saved);
}

namespace helix {
void register_led_widget();
} // namespace helix

// A print on the bed: every surface that runs a user macro asks first.

namespace {

void job_is(const char* print_state) {
    get_printer_state().update_from_status(
        {{"print_stats", {{"state", print_state}, {"filename", "part.gcode"}}}});
    helix::ui::UpdateQueue::instance().drain();
}

/// Taps the top dialog's Run button.
void accept_top_dialog(LVGLUITestFixture& fx) {
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* run = lv_obj_find_by_name(dialog, "btn_primary");
    REQUIRE(run != nullptr);
    lv_obj_send_event(run, LV_EVENT_CLICKED, nullptr);
    fx.process_lvgl(50);
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(QuickButtonMacroFixture,
                 "Quick button asks once before a macro while a print is paused",
                 "[controls][quick_action][macro][held_job]") {
    configure_macro("MY_MACRO");
    build_and_activate();
    job_is("paused");

    ControlsPanelTestAccess::execute_macro(panel, 0);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(script_sent_containing(mock_client, "MY_MACRO"));
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);

    accept_top_dialog(*this);
    CHECK(script_sent_containing(mock_client, "MY_MACRO"));
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    job_is("standby");
}

TEST_CASE_METHOD(QuickButtonMacroFixture,
                 "A home macro control asks before a macro while a print is paused, "
                 "even with its own confirmation off",
                 "[home_macro][macro][held_job]") {
    configure_macro("MY_MACRO");
    helix::MacroParamDefaultRecord record;
    record.ask_for_params = false;
    helix::MacroParamDefaults::instance().set("MY_MACRO", record);

    const helix::HomeMacroRun run{"MY_MACRO", /*require_confirmation=*/false, test_screen(),
                                  "Test"};
    helix::run_home_macro(&mock_api, run);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(script_sent_containing(mock_client, "MY_MACRO"));
    mock_client.clear_gcode_script_history();

    job_is("paused");
    helix::run_home_macro(&mock_api, run);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(script_sent_containing(mock_client, "MY_MACRO"));
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);

    accept_top_dialog(*this);
    CHECK(script_sent_containing(mock_client, "MY_MACRO"));
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    job_is("standby");
}

TEST_CASE_METHOD(QuickButtonMacroFixture,
                 "Print-control macros, by name or by the cancel/pause/resume slots, skip the "
                 "held-job dialog",
                 "[home_macro][macro][held_job]") {
    auto& macros = StandardMacros::instance();
    macros.reset();
    CHECK(macros.is_print_control_macro("CANCEL_PRINT"));
    CHECK(macros.is_print_control_macro("pause"));
    CHECK(macros.is_print_control_macro("RESUME"));
    CHECK_FALSE(macros.is_print_control_macro("CLEAN_NOZZLE"));
    CHECK_FALSE(macros.is_print_control_macro("VENDOR_STOP_JOB"));
    CHECK_FALSE(macros.is_print_control_macro(""));

    // A firmware's own cancel macro, assigned to the slot, counts too.
    macros.set_macro(StandardMacroSlot::Cancel, "VENDOR_STOP_JOB");
    CHECK(macros.is_print_control_macro("VENDOR_STOP_JOB"));

    job_is("paused");
    helix::run_home_macro(
        &mock_api, {"VENDOR_STOP_JOB", /*require_confirmation=*/false, test_screen(), "Test"});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(script_sent_containing(mock_client, "VENDOR_STOP_JOB"));
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    job_is("standby");
}

// The XML event callbacks the Controls panel owns. The XML names them by
// string, so a callback that stops being registered fails silently: the widget
// stays on screen and does nothing.

namespace {

class ControlsCallbacksFixture : public LVGLUITestFixture {
  public:
    ControlsCallbacksFixture() : panel(state(), nullptr) {
        panel.init_subjects();
    }

    ~ControlsCallbacksFixture() override {
        ModalStack::instance().clear();
        helix::ui::UpdateQueue::instance().drain();
        panel.deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Fire a registered callback the way a tap on a widget naming it would.
    void fire(const char* name) {
        lv_event_cb_t cb = lv_xml_get_event_cb(nullptr, name);
        REQUIRE(cb != nullptr);
        lv_obj_t* btn = lv_obj_create(test_screen());
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
        lv_obj_delete(btn);
        helix::ui::UpdateQueue::instance().drain();
    }

    ControlsPanel panel;
};

} // namespace

TEST_CASE_METHOD(ControlsCallbacksFixture, "Controls Motors Off callback raises its confirmation",
                 "[controls][callbacks]") {
    REQUIRE(ModalStack::instance().stack_empty());

    fire("on_calibration_motors");

    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    // Answer it, so the global panel's dialog handle is released.
    lv_obj_t* cancel = lv_obj_find_by_name(dialog, "btn_secondary");
    REQUIRE(cancel != nullptr);
    lv_obj_send_event(cancel, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
}

using nlohmann::json;

namespace {

int homed(const char* subject_name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, subject_name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "ControlsPanel derives its homing subjects from homed_axes",
                 "[controls][homing]") {
    ControlsPanel panel(state(), nullptr);
    panel.init_subjects();

    // XY needs both X and Y; "all" needs all three.
    struct Row {
        const char* axes;
        int x, y, xy, z, all;
    };
    const Row rows[] = {
        {"xyz", 1, 1, 1, 1, 1}, {"", 0, 0, 0, 0, 0},   {"x", 1, 0, 0, 0, 0},
        {"y", 0, 1, 0, 0, 0},   {"xy", 1, 1, 1, 0, 0}, {"z", 0, 0, 0, 1, 0},
        {"xz", 1, 0, 0, 1, 0},  {"yz", 0, 1, 0, 1, 0}, {"xyz", 1, 1, 1, 1, 1},
    };
    for (const auto& row : rows) {
        INFO("homed_axes '" << row.axes << "'");
        state().update_from_status(json{{"toolhead", {{"homed_axes", row.axes}}}});
        helix::ui::UpdateQueue::instance().drain();

        CHECK(homed("x_homed") == row.x);
        CHECK(homed("y_homed") == row.y);
        CHECK(homed("xy_homed") == row.xy);
        CHECK(homed("z_homed") == row.z);
        CHECK(homed("all_homed") == row.all);
    }

    panel.deinit_subjects();
    helix::ui::UpdateQueue::instance().drain();
}

// The Controls Part Fan slider commands the fan the card shows, which can be a
// named fan (fan_generic, output_pin) rather than Klipper's bare [fan]. Driven
// the way the screen drives it: a slider's value_changed reaching the XML callback.

TEST_CASE_METHOD(LVGLUITestFixture, "Controls part fan slider drives the printer's part fan",
                 "[controls][fan]") {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI api{client, state()};
    auto& panel = get_global_controls_panel();
    panel.init_subjects();
    panel.set_api(&api);

    auto slide_to_60 = [&](const std::vector<std::string>& fans, const std::string& part_fan) {
        helix::FanRoleConfig roles;
        roles.part_fan = part_fan;
        state().fan_state().init_fans(fans, roles);
        client.clear_gcode_script_history();
        lv_obj_t* slider = lv_slider_create(test_screen());
        lv_slider_set_range(slider, 0, 100);
        lv_obj_add_event_cb(slider, lv_xml_get_event_cb(nullptr, "on_controls_fan_slider"),
                            LV_EVENT_VALUE_CHANGED, nullptr);
        lv_slider_set_value(slider, 60, LV_ANIM_OFF);
        lv_obj_send_event(slider, LV_EVENT_VALUE_CHANGED, nullptr);
        lv_obj_delete(slider);
        helix::ui::UpdateQueue::instance().drain();
        const auto& h = client.gcode_script_history();
        return std::vector<std::string>(h.begin(), h.end());
    };
    auto has = [](const std::vector<std::string>& h, const std::string& needle) {
        return std::any_of(h.begin(), h.end(), [&](const std::string& l) {
            return l.find(needle) != std::string::npos;
        });
    };

    auto named =
        slide_to_60({"fan_generic part_fan", "heater_fan hotend_fan"}, "fan_generic part_fan");
    CHECK(has(named, "SET_FAN_SPEED FAN=part_fan SPEED=0.60"));
    CHECK_FALSE(has(named, "M106"));
    CHECK(has(slide_to_60({"fan", "heater_fan hotend_fan"}, ""), "M106 S153"));

    panel.set_api(nullptr);
    panel.deinit_subjects();
    state().fan_state().init_fans({});
    helix::ui::UpdateQueue::instance().drain();
}

using namespace helix;

namespace {

/// A ui_button's text label: its label child that is not the icon glyph.
lv_obj_t* text_label(lv_obj_t* btn) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(btn); ++i) {
        lv_obj_t* child = lv_obj_get_child(btn, static_cast<int32_t>(i));
        if (lv_obj_check_type(child, &lv_label_class) && child != ui_button_get_icon(btn)) {
            return child;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "control buttons tile lays its buttons out for its size",
                 "[control_buttons][panel_widget]") {
    PanelWidgetHarness<ControlButtonsWidget> h(test_screen(), "control_buttons");
    lv_obj_t* primary = h.child("btn_primary");
    lv_obj_t* stop = h.child("btn_stop");
    REQUIRE(primary != nullptr);
    REQUIRE(stop != nullptr);
    lv_obj_t* stop_label = text_label(stop);
    REQUIRE(stop_label != nullptr);

    auto inside_root = [&](lv_obj_t* btn) {
        lv_area_t r, b;
        lv_obj_get_coords(h.root(), &r);
        lv_obj_get_coords(btn, &b);
        return b.x1 >= r.x1 && b.y1 >= r.y1 && b.x2 <= r.x2 && b.y2 <= r.y2;
    };

    struct Row {
        const char* name;
        int colspan, rowspan, w, h;
        bool stacked, labels;
        int fills_height; // -1: not pinned at this size
    };
    const Row row = GENERATE(Row{"one cell wide, two tall", 2, 4, 120, 250, true, false, -1},
                             Row{"two cells wide", 4, 2, 300, 120, false, true, -1},
                             Row{"two by two cells", 4, 4, 300, 300, false, true, 1},
                             Row{"one cell tall stays capped", 4, 2, 300, 300, false, true, 0},
                             Row{"one cell", 2, 2, 120, 120, false, false, -1});
    INFO(row.name);
    h.resize(row.colspan, row.rowspan, row.w, row.h);
    if (row.stacked) {
        CHECK(lv_obj_get_y(stop) > lv_obj_get_y(primary));
        CHECK(lv_obj_get_x(stop) == lv_obj_get_x(primary));
    } else {
        CHECK(lv_obj_get_x(stop) > lv_obj_get_x(primary));
        CHECK(lv_obj_get_y(stop) == lv_obj_get_y(primary));
        if (row.fills_height >= 0) {
            const int32_t inner_h = lv_obj_get_content_height(h.root());
            CHECK((lv_obj_get_height(primary) == inner_h) == (row.fills_height == 1));
            CHECK((lv_obj_get_height(stop) == inner_h) == (row.fills_height == 1));
        }
    }
    CHECK(lv_obj_is_hidden(stop_label) != row.labels);
    CHECK(inside_root(primary));
    CHECK(inside_root(stop));
}

TEST_CASE_METHOD(LVGLUITestFixture, "control buttons size labels for the transient labels too",
                 "[control_buttons][panel_widget]") {
    PanelWidgetHarness<ControlButtonsWidget> h(test_screen(), "control_buttons");
    lv_obj_t* primary = h.child("btn_primary");
    REQUIRE(primary != nullptr);
    lv_obj_t* label = text_label(primary);
    REQUIRE(label != nullptr);
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);

    // "Resuming..." is wider than the steady labels; a button sized only for
    // Pause/Resume overflows the moment a resume is in flight.
    const int resuming =
        static_cast<int>(helix::ui::text_width(lv_tr(helix::ui::kControlLabelResuming), font));
    const int resume =
        static_cast<int>(helix::ui::text_width(lv_tr(helix::ui::kControlLabelResume), font));
    REQUIRE(resuming > resume);
    CHECK(h.widget().button_need_px() > resuming);
}

// ControlsPanel opens overlays it does not own
//
// Bed Mesh frees its tree on every close (destroy_on_close), so any copy of
// its root held outside the BedMeshPanel object dangles after a close. The
// panel that opened it must keep no copy and must never delete it.

namespace {

void count_delete(lv_event_t* e) {
    ++(*static_cast<int*>(lv_event_get_user_data(e)));
}

void settle() {
    for (int i = 0; i < 5; ++i) {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        lv_timer_handler();
    }
    process_async_timers();
}

void seed_nav_panels() {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels)
        p = lv_obj_create(lv_screen_active());
    NavigationManager::instance().set_panels(panels.data());
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ControlsPanel destroyed after Bed Mesh opened and closed touches no freed tree",
                 "[controls][bed_mesh][overlay_ownership]") {
    seed_nav_panels();
    auto panel = std::make_unique<ControlsPanel>(state(), nullptr);

    ControlsPanelTestAccess::open_bed_mesh(*panel, lv_screen_active());
    settle();
    lv_obj_t* root = get_global_bed_mesh_panel().get_root();
    REQUIRE(root != nullptr);
    int deletes = 0;
    lv_obj_add_event_cb(root, count_delete, LV_EVENT_DELETE, &deletes);

    NavigationManager::instance().go_back();
    settle();
    REQUIRE(deletes == 1); // destroy_on_close freed it
    CHECK(get_global_bed_mesh_panel().get_root() == nullptr);

    // Under ASAN, a panel that kept a copy of the root would delete freed
    // memory here.
    panel.reset();
    settle();
    CHECK(deletes == 1);

    StaticPanelRegistry::instance().destroy_all();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "destroying ControlsPanel leaves an open Bed Mesh tree to its owner",
                 "[controls][bed_mesh][overlay_ownership]") {
    seed_nav_panels();
    auto panel = std::make_unique<ControlsPanel>(state(), nullptr);

    ControlsPanelTestAccess::open_bed_mesh(*panel, lv_screen_active());
    settle();
    lv_obj_t* root = get_global_bed_mesh_panel().get_root();
    REQUIRE(root != nullptr);
    int deletes = 0;
    lv_obj_add_event_cb(root, count_delete, LV_EVENT_DELETE, &deletes);

    panel.reset();
    settle();
    CHECK(deletes == 0);
    CHECK(get_global_bed_mesh_panel().get_root() == root);

    // The owner still frees it on close.
    NavigationManager::instance().go_back();
    settle();
    CHECK(deletes == 1);
    CHECK(get_global_bed_mesh_panel().get_root() == nullptr);

    StaticPanelRegistry::instance().destroy_all();
}
