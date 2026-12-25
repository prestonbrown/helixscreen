// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_panel_filament.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/filament_panel_test_access.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/scoped_int_subject.h"
#include "../test_helpers/scoped_shared_resource.h"
#include "../test_helpers/zero_lane_numbering.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "filament_database.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "macro_param_overlay.h"
#include "material_settings_manager.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "quick_action_buttons.h"
#include "recovery_fault_overlay.h"
#include "safety_settings_manager.h"
#include "standard_macros.h"
#include "target_tool.h"
#include "target_tool_selection.h"
#include "temperature_controller.h"
#include "theme_manager.h"
#include "tool_state.h"

#include <algorithm>
#include <array>
#include <lvgl.h>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// The Filament panel aims at the tool chosen in its selector: the selector never changes tools,
// and the temperature card, keypad and presets follow the chosen tool's extruder.

using helix::ToolState;
using TA = helix::ui::FilamentPanelTestAccess;

namespace {

/// A plain three-extruder printer (one tool per heater, no AMS backend) with the
/// real FilamentPanel built over the real filament_panel.xml.
struct TargetToolHarness {
    LVGLUITestFixture& fx;
    // No filament system: the default persona's Happy Hare would take T<n> as
    // its own lane change.
    helix::ScopedEnv no_ams{"HELIX_MOCK_AMS", "none"};
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPI api{client, state};
    std::unique_ptr<FilamentPanel> panel;
    lv_obj_t* root = nullptr;
    IMoonrakerAPI* previous_api = nullptr;
    helix_test::ScopedSharedResource<helix::TemperatureController> controller{
        std::make_shared<helix::TemperatureController>(state, &api)};

    explicit TargetToolHarness(LVGLUITestFixture& f) : fx(f) {
        helix::MaterialSettingsManager::instance().init();
        ToolState::instance().init_subjects(true);
        helix::AmsState::instance().init_subjects(true);
        helix::AmsState::instance().clear_backends();
        state.init_subjects(false);
        state.temperature_state().init_extruders({"extruder", "extruder1", "extruder2"});
        state.set_klippy_state_sync(helix::KlippyState::READY);

        helix::PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json{"extruder", "extruder1", "extruder2", "heater_bed"});
        state.set_hardware(hw);
        ToolState::instance().init_tools(hw);
        mount(1);

        previous_api = get_moonraker_api();
        set_moonraker_api(&api);
        panel = std::make_unique<FilamentPanel>(state, &api);
        panel->init_subjects();
        root = static_cast<lv_obj_t*>(lv_xml_create(fx.test_screen(), "filament_panel", nullptr));
        REQUIRE(root != nullptr);
        panel->setup(root, fx.test_screen());
        fx.process_lvgl(30);
        client.clear_gcode_script_history();
    }

    ~TargetToolHarness() {
        helix::ui::UpdateQueue::instance().drain();
        panel.reset();
        // The panel attached the process-wide TargetTool to this harness's
        // PrinterState. Hand it back to the app's while these subjects still
        // live: their storage dies with the harness, never deinited, and the
        // observers left on them would be lost.
        helix::ui::TargetTool::instance().attach(get_printer_state());
        set_moonraker_api(previous_api);
        helix::AmsState::instance().clear_backends();
        helix::ui::UpdateQueue::instance().drain();
        // Process-wide: a parked tool changer here would aim the next file's panel.
        helix::AmsState::instance().deinit_subjects();
        ToolState::instance().deinit_subjects();
    }

    void mount(int tool) {
        static const char* kNames[] = {"extruder", "extruder1", "extruder2"};
        ToolState::instance().update_from_status({{"toolhead", {{"extruder", kNames[tool]}}}});
        state.update_from_status({{"toolhead", {{"extruder", kNames[tool]}}}});
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(ToolState::instance().active_tool_index() == tool);
    }

    void choose(int tool) {
        TA::choose_target(tool);
    }

    [[nodiscard]] bool sent_line(const std::string& line) const {
        const auto& h = client.gcode_script_history();
        return std::find(h.begin(), h.end(), line) != h.end();
    }

    [[nodiscard]] int action() const {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, "filament_target_tool_action");
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    }

    [[nodiscard]] bool sent(const std::string& needle) const {
        const auto& h = client.gcode_script_history();
        return std::any_of(h.begin(), h.end(), [&](const std::string& l) {
            return l.find(needle) != std::string::npos;
        });
    }
};

} // namespace

TEST_CASE_METHOD(
    LVGLUITestFixture,
    "Filament panel: choosing a tool aims the panel, card and presets without a change",
    "[filament][target_tool]") {
    TargetToolHarness h(*this);
    h.state.update_from_status(
        {{"extruder1", {{"target", 180.0}}}, {"extruder2", {{"target", 230.0}}}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(TA::nozzle_target(*h.panel) == 180);

    h.choose(2);
    CHECK(TA::target_tool(*h.panel) == 2);
    CHECK(h.client.gcode_script_history().empty());
    // Not merely deferred behind the tool-change confirmation either.
    CHECK(Modal::get_top() == nullptr);
    CHECK(ToolState::instance().active_tool_index() == 1);
    h.fx.process_lvgl(20);
    CHECK(TA::nozzle_target(*h.panel) == 230);

    TA::handle_preset_button(*h.panel, 0);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(h.sent("HEATER=extruder2 TARGET="));
    CHECK(h.sent("HEATER=heater_bed TARGET="));
    CHECK_FALSE(h.sent("HEATER=extruder1 "));

    // A tool change moves the aim with it.
    h.mount(0);
    CHECK(TA::target_tool(*h.panel) == 0);

    // A pick past a shrunk tool list falls back inside it.
    h.choose(2);
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json{"extruder", "extruder1", "heater_bed"});
    ToolState::instance().init_tools(hw);
    helix::ui::UpdateQueue::instance().drain();
    h.fx.process_lvgl(20);
    CHECK(TA::target_tool(*h.panel) < 2);
}

namespace {

/// Leaves "Confirm tool changes" as the test found it.
struct ConfirmSetting {
    bool saved = helix::SafetySettingsManager::instance().get_tool_change_require_confirmation();
    explicit ConfirmSetting(bool on) {
        helix::SafetySettingsManager::instance().set_tool_change_require_confirmation(on);
    }
    ~ConfirmSetting() {
        helix::SafetySettingsManager::instance().set_tool_change_require_confirmation(saved);
    }
};

void settle(TargetToolHarness& h, uint32_t ms = 50) {
    helix::ui::UpdateQueue::instance().drain();
    h.fx.process_lvgl(ms);
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Filament panel: extrude picks the target up and waits until it is mounted",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    ConfirmSetting confirm(false);
    // Hot enough that extrusion needs no preheat.
    h.state.update_from_status(
        {{"extruder1", {{"temperature", 220.0}}}, {"extruder2", {{"temperature", 220.0}}}});
    settle(h);

    // The mounted tool moves with no tool change.
    h.client.clear_gcode_script_history();
    TA::handle_extrude_button(*h.panel);
    settle(h);
    CHECK(h.sent("G1 E"));
    CHECK_FALSE(h.sent_line("T1"));

    h.choose(2);
    h.client.clear_gcode_script_history();

    TA::handle_extrude_button(*h.panel);
    settle(h);
    CHECK(h.sent_line("T2"));
    CHECK_FALSE(h.sent("G1 E"));

    SECTION("the move follows the tool's arrival") {
        h.mount(2);
        settle(h);
        CHECK(h.sent("G1 E"));
    }
    SECTION("leaving the panel drops the move") {
        h.panel->on_deactivate(DeactivateReason::NavigateAway);
        h.mount(2);
        settle(h);
        CHECK_FALSE(h.sent("G1 E"));
    }
    SECTION("Klipper leaving ready drops the move") {
        h.state.set_klippy_state_sync(helix::KlippyState::SHUTDOWN);
        settle(h);
        h.state.set_klippy_state_sync(helix::KlippyState::READY);
        h.mount(2);
        settle(h);
        CHECK_FALSE(h.sent("G1 E"));
    }
    SECTION("no arrival: the move is dropped") {
        h.fx.process_lvgl(helix::ui::kToolArrivalTimeoutMs + 500);
        settle(h);
        CHECK_FALSE(h.sent("G1 E"));
        h.mount(2);
        settle(h);
        CHECK_FALSE(h.sent("G1 E"));
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "Filament panel: Pick up is refused while printing",
                 "[filament][target_tool][confirm]") {
    TargetToolHarness h(*this);
    ConfirmSetting confirm(true);
    h.choose(2);
    h.state.update_from_status({{"print_stats", {{"state", "printing"}}}});
    settle(h);
    h.client.clear_gcode_script_history();
    TA::handle_target_tool_action(*h.panel);
    settle(h);
    CHECK_FALSE(h.sent_line("T2"));
    CHECK(ModalStack::instance().stack_empty());
}

// Pause, change heads, RESUME is how a print goes on after a runout: Pick up
// answers to the tool-change verdict, which confirms the swap on a paused job
// whatever the setting says.
TEST_CASE_METHOD(LVGLUITestFixture, "Filament panel: Pick up stays open on a paused print and asks",
                 "[filament][target_tool][confirm]") {
    TargetToolHarness h(*this);
    ConfirmSetting confirm(false);
    h.choose(2);
    // The panel reads the harness's state; a moves_machine guard reads the app's.
    for (helix::PrinterState* s : {&h.state, &state()}) {
        s->update_from_status({{"print_stats", {{"state", "paused"}}}});
    }
    settle(h);
    lv_obj_t* pickup = lv_obj_find_by_name(h.root, "btn_target_tool_pickup");
    REQUIRE(pickup != nullptr);
    CHECK_FALSE(lv_obj_has_state(pickup, LV_STATE_DISABLED));

    h.client.clear_gcode_script_history();
    TA::handle_target_tool_action(*h.panel);
    settle(h);
    CHECK_FALSE(h.sent_line("T2"));
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    helix::test::answer_top_modal("btn_primary");
    settle(h);
    CHECK(h.sent_line("T2"));
}

namespace {

/// A filament system that feeds nothing itself (a tool changer without a
/// firmware feed command), or one that owns the load when `owns_load` is set.
/// It mounts a tool the way the tool changer backend does: a Tn to Klipper.
class ToolChangerLikeBackend : public helix::AmsBackendMock {
  public:
    explicit ToolChangerLikeBackend(IMoonrakerAPI& api) : helix::AmsBackendMock(3), api_(api) {}
    bool owns_load = false;
    int load_calls = 0;
    int change_tool_calls = 0;
    [[nodiscard]] bool requires_slot_selection_for_load() const override {
        return owns_load;
    }
    [[nodiscard]] bool needs_unload_before_load(const helix::AmsSystemInfo&, int) const override {
        return false;
    }
    helix::AmsError load_filament(int) override {
        ++load_calls;
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError change_tool(int tool) override {
        ++change_tool_calls;
        api_.execute_gcode("T" + std::to_string(tool), nullptr, nullptr);
        return helix::AmsErrorHelper::success();
    }

  private:
    IMoonrakerAPI& api_;
};

/// Installs the backend for one case and clears the user's macro choice after.
struct FilamentSystem {
    ToolChangerLikeBackend* backend = nullptr;
    explicit FilamentSystem(TargetToolHarness& h) {
        auto owned = std::make_unique<ToolChangerLikeBackend>(h.api);
        backend = owned.get();
        helix::AmsState::instance().set_backend(std::move(owned));
    }
    ~FilamentSystem() {
        StandardMacros::instance().set_macro(StandardMacroSlot::LoadFilament, "");
        StandardMacros::instance().set_macro(StandardMacroSlot::UnloadFilament, "");
    }
};

/// Index of the first sent line containing @p needle, or -1.
int sent_index(const TargetToolHarness& h, const std::string& needle) {
    const auto& hist = h.client.gcode_script_history();
    for (size_t i = 0; i < hist.size(); ++i) {
        if (hist[i].find(needle) != std::string::npos) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

/// A macro the printer does not describe opens the Run Macro prompt; run it.
void run_macro_prompt(TargetToolHarness& h) {
    settle(h, 50); // the push settles and the panel answers taps
    lv_obj_t* prompt = helix::get_macro_param_overlay().surface();
    REQUIRE(prompt != nullptr);
    lv_obj_send_event(lv_obj_find_by_name(prompt, "btn_run"), LV_EVENT_CLICKED, nullptr);
    settle(h, 200);
}

} // namespace

// The user's Load or Unload macro takes no tool argument: it feeds whichever head
// is mounted, so the chosen tool goes on first even though a backend exists.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Filament panel: a user's load or unload macro runs on the chosen tool",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    ConfirmSetting confirm(false);
    FilamentSystem fs(h);
    h.state.update_from_status(
        {{"extruder1", {{"temperature", 220.0}}}, {"extruder2", {{"temperature", 220.0}}}});
    settle(h);

    SECTION("Load") {
        StandardMacros::instance().set_macro(StandardMacroSlot::LoadFilament, "MY_LOAD");
        h.choose(2);
        h.client.clear_gcode_script_history();
        TA::handle_load_button(*h.panel);
        settle(h);
        REQUIRE(h.sent_line("T2"));
        CHECK_FALSE(h.sent("MY_LOAD"));
        h.mount(2);
        settle(h, 200);
        run_macro_prompt(h);
        REQUIRE(sent_index(h, "MY_LOAD") >= 0);
        CHECK(sent_index(h, "T2") < sent_index(h, "MY_LOAD"));
    }
    SECTION("Unload") {
        StandardMacros::instance().set_macro(StandardMacroSlot::UnloadFilament, "MY_UNLOAD");
        h.choose(2);
        h.client.clear_gcode_script_history();
        TA::handle_unload_button(*h.panel, 2);
        settle(h);
        REQUIRE(h.sent_line("T2"));
        CHECK_FALSE(h.sent("MY_UNLOAD"));
        h.mount(2);
        settle(h, 200);
        run_macro_prompt(h);
        REQUIRE(sent_index(h, "MY_UNLOAD") >= 0);
        CHECK(sent_index(h, "T2") < sent_index(h, "MY_UNLOAD"));
    }
    SECTION("the chosen tool already mounted: no tool change") {
        StandardMacros::instance().set_macro(StandardMacroSlot::LoadFilament, "MY_LOAD");
        h.client.clear_gcode_script_history();
        TA::handle_load_button(*h.panel);
        settle(h, 200);
        run_macro_prompt(h);
        CHECK(h.sent("MY_LOAD"));
        CHECK_FALSE(h.sent_line("T1"));
    }
}

namespace {

int count_sent(const TargetToolHarness& h, const std::string& needle) {
    const auto& hist = h.client.gcode_script_history();
    return static_cast<int>(std::count_if(hist.begin(), hist.end(), [&](const std::string& l) {
        return l.find(needle) != std::string::npos;
    }));
}

} // namespace

// A tap while a pickup is on its way withdraws the step waiting on it, even
// before the change is accepted; it never asks for the tool again. A fault that
// covers the panel withdraws it too.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Filament panel: a second tap while the tool is on its way changes tool once",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    ConfirmSetting confirm(false);
    FilamentSystem fs(h);
    h.state.update_from_status({{"extruder2", {{"temperature", 220.0}}}});
    settle(h);
    StandardMacros::instance().set_macro(StandardMacroSlot::LoadFilament, "MY_LOAD");
    h.choose(2);
    h.client.clear_gcode_script_history();

    SECTION("Load tapped again before the change is accepted") {
        TA::handle_load_button(*h.panel);
        TA::handle_load_button(*h.panel);
        settle(h);
        h.mount(2);
        settle(h, 200);
        CHECK(count_sent(h, "T2") == 1);
        CHECK_FALSE(h.sent("MY_LOAD"));
        CHECK(ModalStack::instance().top_dialog() == nullptr);
    }
    SECTION("a printer fault opens over the panel") {
        auto& nav = NavigationManager::instance();
        std::array<lv_obj_t*, kUiPanelCount> panels{};
        panels[static_cast<int>(helix::PanelId::Filament)] = h.root;
        nav.set_panels(panels.data());
        nav.set_active(helix::PanelId::Filament);
        nav.register_panel_instance(helix::PanelId::Filament, h.panel.get());
        TA::handle_load_button(*h.panel);
        settle(h);
        REQUIRE(h.sent_line("T2"));
        auto& fault = helix::ui::get_recovery_fault_overlay();
        REQUIRE(fault.show_fault(lv_screen_active(), "Jam", "Lane 1 jammed", {}));
        settle(h);
        REQUIRE(fault.is_open());
        // No step waits for the tool any more.
        CHECK(static_cast<IPanelLifecycle*>(h.panel.get())->rebuild_safe());
        h.mount(2);
        settle(h, 200);
        CHECK_FALSE(h.sent("MY_LOAD"));
        fault.hide();
        settle(h, 400);
        nav.register_panel_instance(helix::PanelId::Filament, nullptr);
        nav.set_active(helix::PanelId::Home);
    }
    SECTION("Pick up tapped twice") {
        TA::handle_target_tool_action(*h.panel);
        TA::handle_target_tool_action(*h.panel);
        settle(h);
        CHECK(count_sent(h, "T2") == 1);
    }
}

// FilamentPanel::update_status() may skip re-rendering a constant arm, but never a changed one,
// so every arm records itself; the interpolating arms return early and are the easy ones to
// miss. An unset nozzle target renders as a dash.

using namespace helix;

namespace {

/// A FilamentPanel built from real XML, which is what supplies status_icon_ and
/// the status label. Constructing the panel without it would exercise the arm
/// logic against widgets that do not exist.
struct StatusHarness {
    explicit StatusHarness(LVGLUITestFixture& f) : fx(f) {
        // The panel wires observers on ToolState + AmsState in its ctor.
        ToolState::instance().init_subjects(true);
        AmsState::instance().init_subjects(true);

        panel = std::make_unique<FilamentPanel>(fx.state(), fx.api());
        panel->init_subjects();

        root = static_cast<lv_obj_t*>(lv_xml_create(fx.test_screen(), "filament_panel", nullptr));
        REQUIRE(root != nullptr);
        panel->setup(root, fx.test_screen());
        fx.process_lvgl(30);
    }

    /// Drive the nozzle through PrinterState, the way Moonraker does, so the
    /// panel's own temperature observers set the members update_status() reads.
    void set_nozzle(double current, double target) {
        nlohmann::json status = {{"extruder", {{"temperature", current}, {"target", target}}}};
        fx.state().update_from_status(status);
        helix::ui::UpdateQueue::instance().drain();
        fx.process_lvgl(10);
    }

    /// What a user would actually be reading off the status line.
    std::string status_text() const {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "filament_status");
        REQUIRE(s != nullptr);
        const char* v = lv_subject_get_string(s);
        return v ? v : "";
    }

    LVGLUITestFixture& fx;
    std::unique_ptr<FilamentPanel> panel;
    lv_obj_t* root = nullptr;
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "FilamentPanel: returning to a cached arm still repaints",
                 "[filament][status][panel]") {
    StatusHarness h(*this);

    // Ready -> the constant arm records itself.
    h.set_nozzle(210.0, 0.0);
    TA::update_status(*h.panel);
    const std::string ready = h.status_text();
    REQUIRE_FALSE(ready.empty());

    // Heating: an interpolating arm, which returns early from the middle of the
    // function. If it does not record itself, the marker still reads "Ready".
    h.set_nozzle(40.0, 210.0);
    TA::update_status(*h.panel);
    const std::string heating = h.status_text();
    REQUIRE(heating != ready);

    // Back to Ready. This is the assertion the cache can break: with a stale
    // marker the early-out fires and the panel is stranded on the heating text
    // for the rest of the session.
    h.set_nozzle(210.0, 0.0);
    TA::update_status(*h.panel);
    CHECK(h.status_text() == ready);
}

TEST_CASE_METHOD(LVGLUITestFixture, "FilamentPanel: an unset nozzle target reads as a dash",
                 "[filament][panel][temp_format]") {
    auto text = []() {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "filament_temp_display");
        REQUIRE(s != nullptr);
        return std::string(lv_subject_get_string(s));
    };

    {
        // The constructor's text, read before setup() wires the temperature
        // observers that would overwrite it.
        ToolState::instance().init_subjects(true);
        AmsState::instance().init_subjects(true);
        FilamentPanel panel(state(), api());
        panel.init_subjects();
        CHECK(text().find("/ 0") == std::string::npos);
        CHECK(text().find("—") != std::string::npos);
    }

    StatusHarness h(*this);
    h.set_nozzle(210.0, 0.0);
    CHECK(text() == "210 / —°C");

    h.set_nozzle(40.0, 215.0);
    CHECK(text() == "40 / 215°C");
}

// The Operations card in the real Filament panel: Clean follows the
// CleanNozzle macro slot, and the extrude speed dropdown stays filled wherever
// the layout moves it.

namespace {

/// Resolve every standard macro slot against a printer reporting @p macros.
void discover_macros(std::initializer_list<const char*> macros) {
    nlohmann::json objects = nlohmann::json::array({"extruder", "heater_bed", "gcode_move"});
    for (const char* m : macros) {
        objects.push_back(std::string("gcode_macro ") + m);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    StandardMacros::instance().init(hw, "");
}

/// The real FilamentPanel over the real filament_panel.xml.
struct CleanHarness {
    LVGLUITestFixture& fx;
    std::unique_ptr<FilamentPanel> panel;
    lv_obj_t* root = nullptr;

    explicit CleanHarness(LVGLUITestFixture& f) : fx(f) {
        ToolState::instance().init_subjects(true);
        AmsState::instance().init_subjects(true);
        AmsState::instance().clear_backends();
        panel = std::make_unique<FilamentPanel>(fx.state(), fx.api());
        panel->init_subjects();
        root = static_cast<lv_obj_t*>(lv_xml_create(fx.test_screen(), "filament_panel", nullptr));
        REQUIRE(root != nullptr);
        panel->setup(root, fx.test_screen());
        fx.process_lvgl(30);
    }

    ~CleanHarness() {
        panel.reset();
        AmsState::instance().clear_backends();
        AmsState::instance().deinit_subjects();
        ToolState::instance().deinit_subjects();
        StandardMacros::instance().reset();
    }

    [[nodiscard]] bool clean_hidden() {
        fx.process_lvgl(10);
        lv_obj_t* btn = lv_obj_find_by_name(root, "btn_clean_nozzle");
        REQUIRE(btn != nullptr);
        return lv_obj_is_hidden(btn);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Filament panel: Clean shows only while the slot resolves",
                 "[filament][clean_nozzle]") {
    discover_macros({});
    CleanHarness h(*this);
    CHECK(h.clean_hidden());

    // A Klipper restart that brings a nozzle-clean macro re-resolves the slot.
    discover_macros({"CLEAN_NOZZLE"});
    CHECK_FALSE(h.clean_hidden());

    discover_macros({});
    CHECK(h.clean_hidden());
}

// A rotation rebuilds the Operations card, and with it the <if> pair that puts
// the speed dropdown in the heading or beside the heads. A head-count change
// afterwards moves the dropdown again; the panel must fill the one it lands in.
TEST_CASE_METHOD(
    LVGLUITestFixture,
    "Filament panel: the speed dropdown stays filled after a rotation and a head change",
    "[filament][clean_nozzle]") {
    discover_macros({});
    helix::test::ScopedIntSubject single_head("target_tool_multi_head", 0);
    CleanHarness h(*this);
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(portrait != nullptr);
    const int was_portrait = lv_subject_get_int(portrait);
    lv_subject_set_int(portrait, was_portrait ? 0 : 1);
    process_lvgl(10);
    lv_subject_set_int(portrait, was_portrait);
    process_lvgl(10);

    lv_subject_set_int(lv_xml_get_subject(nullptr, "target_tool_multi_head"), 1);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(10);

    lv_obj_t* dd = lv_obj_find_by_name(h.root, "extrude_speed_dropdown");
    REQUIRE(dd != nullptr);
    CHECK(lv_dropdown_get_option_count(dd) > 0);
    const char* text = lv_dropdown_get_text(dd);
    REQUIRE(text != nullptr);
    CHECK(std::string(text).find("mm/s") != std::string::npos);
}
