// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_panel_target_tool.cpp
 * @brief The Filament panel aims at the tool chosen in its selector: the
 *        selector never changes tools, and the temperature card, keypad and
 *        presets follow the chosen tool's extruder.
 */

#include "ui_modal.h"
#include "ui_panel_filament.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/filament_panel_test_access.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/scoped_shared_resource.h"
#include "../test_helpers/zero_lane_numbering.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "filament_database.h"
#include "material_settings_manager.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "safety_settings_manager.h"
#include "standard_macros.h"
#include "target_tool.h"
#include "target_tool_selection.h"
#include "temperature_controller.h"
#include "tool_state.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Filament panel: choosing a tool aims the panel without a tool change",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    h.choose(2);
    CHECK(TA::target_tool(*h.panel) == 2);
    CHECK(h.client.gcode_script_history().empty());
    // Not merely deferred behind the tool-change confirmation either.
    CHECK(Modal::get_top() == nullptr);
    CHECK(ToolState::instance().active_tool_index() == 1);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Filament panel: the temperature card shows the chosen tool",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    h.state.update_from_status(
        {{"extruder1", {{"target", 180.0}}}, {"extruder2", {{"target", 230.0}}}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(TA::nozzle_target(*h.panel) == 180);
    h.choose(2);
    h.fx.process_lvgl(20);
    CHECK(TA::nozzle_target(*h.panel) == 230);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Filament panel: a material preset heats the chosen tool",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    h.choose(2);
    TA::handle_preset_button(*h.panel, 0);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(h.sent("HEATER=extruder2 TARGET="));
    CHECK(h.sent("HEATER=heater_bed TARGET="));
    CHECK_FALSE(h.sent("HEATER=extruder1 "));
}

TEST_CASE_METHOD(LVGLUITestFixture, "Filament panel: a tool change moves the selection",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    h.choose(2);
    h.mount(0);
    CHECK(TA::target_tool(*h.panel) == 0);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Filament panel: the nozzle row names the target as the screen numbers it",
                 "[filament][target_tool][numbering]") {
    TargetToolHarness h(*this);
    auto text = [](const char* subject) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, subject);
        REQUIRE(s != nullptr);
        return std::string(lv_subject_get_string(s));
    };
    h.choose(1);
    CHECK(text("target_nozzle_label") == "Nozzle 2");
    CHECK(text("target_tool_number") == "2");
    {
        ScopedZeroLaneNumbering zero;
        h.choose(1);
        CHECK(text("target_nozzle_label") == "Nozzle 1");
        CHECK(text("target_tool_number") == "1");
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Filament panel: a pick past a shrunk tool list falls back to T0",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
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

TEST_CASE_METHOD(LVGLUITestFixture, "Filament panel: a declined pickup sends no extrusion",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    ConfirmSetting confirm(true);
    h.state.update_from_status({{"extruder2", {{"temperature", 220.0}}}});
    settle(h);
    h.choose(2);
    h.client.clear_gcode_script_history();

    TA::handle_extrude_button(*h.panel);
    settle(h);
    REQUIRE(Modal::get_top() != nullptr);
    Modal::hide(Modal::get_top());
    h.fx.process_lvgl(500);
    settle(h);
    CHECK_FALSE(h.sent_line("T2"));
    CHECK_FALSE(h.sent("G1 E"));
}

TEST_CASE_METHOD(LVGLUITestFixture, "Filament panel: extruding the mounted tool changes no tool",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    ConfirmSetting confirm(false);
    h.state.update_from_status({{"extruder1", {{"temperature", 220.0}}}});
    settle(h);
    h.client.clear_gcode_script_history();
    TA::handle_extrude_button(*h.panel);
    settle(h);
    CHECK(h.sent("G1 E"));
    CHECK_FALSE(h.sent_line("T1"));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Filament panel: with no filament system, Load picks the target up first",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    ConfirmSetting confirm(false);
    h.choose(2);
    h.client.clear_gcode_script_history();
    TA::handle_load_button(*h.panel);
    settle(h);
    REQUIRE_FALSE(h.client.gcode_script_history().empty());
    CHECK(h.client.gcode_script_history().front() == "T2");
}

TEST_CASE_METHOD(LVGLUITestFixture, "Filament panel: the Pick up button follows the target",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    ConfirmSetting confirm(false);
    // Mounted tool targeted; a plain multi-extruder cannot park.
    CHECK(h.action() == static_cast<int>(helix::ui::TargetToolAction::None));
    h.choose(2);
    CHECK(h.action() == static_cast<int>(helix::ui::TargetToolAction::PickUp));

    h.client.clear_gcode_script_history();
    TA::handle_target_tool_action(*h.panel);
    settle(h);
    CHECK(h.sent_line("T2"));
}

// With "Confirm tool changes" on, Pick up waits on the dialog; a change that
// does not happen leaves the panel aimed where it was.
TEST_CASE_METHOD(LVGLUITestFixture, "Filament panel: Pick up asks first",
                 "[filament][target_tool][confirm]") {
    TargetToolHarness h(*this);
    ConfirmSetting confirm(true);
    h.choose(2);
    h.client.clear_gcode_script_history();
    TA::handle_target_tool_action(*h.panel);
    settle(h);
    CHECK_FALSE(h.sent_line("T2"));
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);

    SECTION("confirming changes tool") {
        helix::test::answer_top_modal("btn_primary");
        settle(h);
        CHECK(h.sent_line("T2"));
    }
    SECTION("cancelling changes nothing and keeps the aim") {
        helix::test::answer_top_modal("btn_secondary");
        settle(h);
        CHECK_FALSE(h.sent_line("T2"));
        CHECK(TA::target_tool(*h.panel) == 2);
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

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Filament panel: with the carriage empty a preset skips the mounted-tool macro",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    filament::MaterialOverride heat;
    heat.preheat_macro = std::string("HEAT_PLA");
    heat.macro_handles_heating = true;
    helix::MaterialSettingsManager::instance().set_override("PLA", heat);
    // A tool changer: T1 mounted, then parked, leaving the carriage empty and
    // the panel still aimed at T1.
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json{"toolchanger", "tool T0", "tool T1", "tool T2", "extruder",
                                    "extruder1", "extruder2", "heater_bed",
                                    "gcode_macro HEAT_PLA"});
    h.state.set_hardware(hw);
    ToolState::instance().init_tools(hw);
    ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", 1}}}});
    settle(h);
    ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", -1}}}});
    settle(h);
    REQUIRE(ToolState::instance().active_tool_index() == -1);
    REQUIRE(TA::target_tool(*h.panel) == 1);
    h.client.clear_gcode_script_history();

    TA::handle_preset_button(*h.panel, 0);
    settle(h);
    CHECK_FALSE(h.sent("HEAT_PLA"));
    CHECK(h.sent("SET_HEATER_TEMPERATURE HEATER=extruder"));
    helix::MaterialSettingsManager::instance().clear_override("PLA");
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Filament panel: the tool cells keep their width when Pick up flips to Park",
                 "[filament][target_tool][layout]") {
    TargetToolHarness h(*this);
    lv_subject_t* action = lv_xml_get_subject(nullptr, "filament_target_tool_action");
    REQUIRE(action != nullptr);
    auto cell_width = [&] {
        helix::ui::UpdateQueue::instance().drain();
        h.fx.process_lvgl(30);
        lv_obj_t* cell = lv_obj_find_by_name(h.root, "tool_target_cell_0");
        REQUIRE(cell != nullptr);
        lv_obj_update_layout(cell);
        return lv_obj_get_width(cell);
    };

    // Another tool chosen: the button reads Pick up.
    h.choose(2);
    REQUIRE(h.action() == static_cast<int>(helix::ui::TargetToolAction::PickUp));
    lv_obj_t* pickup = lv_obj_find_by_name(h.root, "btn_target_tool_pickup");
    lv_obj_t* park = lv_obj_find_by_name(h.root, "btn_target_tool_park");
    REQUIRE(pickup != nullptr);
    REQUIRE(park != nullptr);
    const int32_t with_pickup = cell_width();
    REQUIRE_FALSE(lv_obj_is_hidden(pickup));
    REQUIRE(with_pickup > 0);

    // The mounted tool chosen on a printer that can park: the button reads Park.
    lv_subject_set_int(action, static_cast<int>(helix::ui::TargetToolAction::Park));
    const int32_t with_park = cell_width();
    REQUIRE_FALSE(lv_obj_is_hidden(park));
    REQUIRE(lv_obj_is_hidden(pickup));

    CHECK(with_park == with_pickup);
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
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    helix::test::answer_top_modal("btn_primary");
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

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Filament panel: a backend-owned load mounts nothing from the panel",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    ConfirmSetting confirm(false);
    FilamentSystem fs(h);
    fs.backend->owns_load = true;
    h.state.update_from_status({{"extruder2", {{"temperature", 220.0}}}});
    settle(h);
    h.choose(2);
    h.client.clear_gcode_script_history();
    TA::handle_load_button(*h.panel);
    settle(h, 200);
    CHECK(fs.backend->load_calls == 1);
    CHECK(fs.backend->change_tool_calls == 0);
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
// before the change is accepted; it never asks for the tool again.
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
    SECTION("Pick up tapped twice") {
        TA::handle_target_tool_action(*h.panel);
        TA::handle_target_tool_action(*h.panel);
        settle(h);
        CHECK(count_sent(h, "T2") == 1);
    }
}

// No macro and a backend that does not feed: the raw fallback extrudes from
// whichever head is mounted, so it waits for the chosen one too.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Filament panel: the raw load fallback on a filament system picks the target up",
                 "[filament][target_tool]") {
    TargetToolHarness h(*this);
    ConfirmSetting confirm(false);
    FilamentSystem fs(h);
    REQUIRE(StandardMacros::instance().get(StandardMacroSlot::LoadFilament).is_empty());
    h.choose(2);
    h.client.clear_gcode_script_history();
    TA::handle_load_button(*h.panel);
    settle(h);
    CHECK(h.sent_line("T2"));
    CHECK(fs.backend->load_calls == 0);
}
