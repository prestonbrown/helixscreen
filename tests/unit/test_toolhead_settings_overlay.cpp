// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_toolhead_settings_overlay.cpp
 * @brief The Toolhead settings overlay: a card per physical head, its size dropdown on the
 *        size the head reports, and a pick that asks before it changes anything.
 */

#include "ui_bypass_spool_widget.h"
#include "ui_color_picker_view.h"
#include "ui_filament_motion_glyph.h"
#include "ui_filament_path_canvas.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_settings_toolhead.h"
#include "ui_swatch.h"
#include "ui_system_path_canvas.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/http_executor.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "nozzle_size.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_filament_path_plan.h"
#include "src/ui/filament/ui_system_path_plan.h"
#include "tool_state.h"
#include "unit_colors.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

struct ToolheadFixture : LVGLUITestFixture {
    ToolheadFixture() {
        std::array<lv_obj_t*, kUiPanelCount> panels{};
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
    }
    ~ToolheadFixture() override {
        StaticPanelRegistry::instance().destroy_all();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
        get_printer_state().temperature_state().init_extruders({"extruder"});
        get_printer_state().set_hardware(helix::PrinterDiscovery{});
        helix::nozzle_size::set_size_command_state(helix::nozzle_size::CommandProbe::Unknown);
    }

    /// Opens the overlay on a printer with @p extruders whose config names the nozzle
    /// sizes in @p sizes ({"extruder": {"nozzle_diameter": 0.4}, ...}); the printer reports
    /// no live diameter, as stock Klipper does.
    void configure(const std::vector<std::string>& extruders, const nlohmann::json& sizes,
                   bool kalico = false) {
        auto& state = get_printer_state();
        // A printer whose command probe has not been run is a plain one: no size command.
        if (helix::nozzle_size::size_command_state() == helix::nozzle_size::CommandProbe::Unknown) {
            helix::nozzle_size::set_size_command_state(helix::nozzle_size::CommandProbe::Absent);
        }
        nlohmann::json settings = nlohmann::json::object();
        for (const auto& [name, section] : sizes.items()) {
            settings[name] = {{"max_temp", 300.0}, {"nozzle_diameter", section["nozzle_diameter"]}};
        }
        state.set_klippy_state_sync(KlippyState::READY);
        helix::PrinterDiscovery hw;
        hw.parse_fit_limits(settings);
        hw.set_is_kalico(kalico);
        state.set_hardware(hw);
        state.temperature_state().init_extruders(extruders);
        helix::ui::UpdateQueue::instance().drain();
    }

    void open(const std::vector<std::string>& extruders, const nlohmann::json& sizes,
              bool kalico = false) {
        configure(extruders, sizes, kalico);
        REQUIRE(helix::settings::get_toolhead_settings_overlay().show(lv_screen_active()));
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    static lv_obj_t* size_dropdown(const char* head) {
        lv_obj_t* card = lv_obj_find_by_name(lv_screen_active(), head);
        return card ? lv_obj_find_by_name(card, "dropdown") : nullptr;
    }
};

} // namespace

TEST_CASE_METHOD(ToolheadFixture, "toolhead settings: each head's dropdown shows its own size",
                 "[toolhead_settings][nozzle_size]") {
    open({"extruder", "extruder1"},
         {{"extruder", {{"nozzle_diameter", 0.4}}}, {"extruder1", {{"nozzle_diameter", 0.6}}}});
    lv_obj_t* head0 = size_dropdown("head_0");
    lv_obj_t* head1 = size_dropdown("head_1");
    REQUIRE((head0 && head1));
    char buf[32];
    lv_dropdown_get_selected_str(head0, buf, sizeof buf);
    CHECK(std::string(buf) == "0.4 mm");
    lv_dropdown_get_selected_str(head1, buf, sizeof buf);
    CHECK(std::string(buf) == "0.6 mm");
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead settings: a pick asks about the head it was made on",
                 "[toolhead_settings][nozzle_size]") {
    open({"extruder", "extruder1"},
         {{"extruder", {{"nozzle_diameter", 0.4}}}, {"extruder1", {{"nozzle_diameter", 0.4}}}});

    const auto asked_about = [](const char* head) {
        lv_obj_t* dd = size_dropdown(head);
        REQUIRE(dd != nullptr);
        lv_dropdown_set_selected(dd, 5); // 0.6 mm
        lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(ModalStack::instance().top_dialog() != nullptr);
        const std::string text = helix::test::top_modal_text();
        helix::test::answer_top_modal("btn_secondary");
        helix::ui::UpdateQueue::instance().drain();
        return text;
    };
    const std::string first = asked_about("head_0");
    const std::string second = asked_about("head_1");
    // The question names the head: two heads, two different questions.
    CHECK(first != second);
}

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead settings: a flow type on a plain printer applies at once",
                 "[toolhead_settings][nozzle_size]") {
    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}});
    lv_obj_t* card = lv_obj_find_by_name(lv_screen_active(), "head_0");
    REQUIRE(card != nullptr);
    lv_obj_t* row = lv_obj_find_by_name(card, "flow_row");
    lv_obj_t* dd = row ? lv_obj_find_by_name(row, "dropdown") : nullptr;
    REQUIRE(dd != nullptr);
    // Nobody has said: the first entry is "Not set", which goes once a type is picked.
    REQUIRE(lv_dropdown_get_option_count(dd) == 3);
    REQUIRE(lv_dropdown_get_selected(dd) == 0);

    SettingsManager& settings = SettingsManager::instance();
    settings.clear_nozzle_flow(0);
    REQUIRE_FALSE(settings.get_nozzle_flow_set(0));
    lv_dropdown_set_selected(dd, 2); // High Flow
    lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(settings.get_nozzle_high_flow(0));

    // Rebuilt after the pick: the "Not set" entry is gone and High Flow is selected.
    lv_obj_t* after =
        lv_obj_find_by_name(lv_obj_find_by_name(lv_screen_active(), "flow_row"), "dropdown");
    REQUIRE(after != nullptr);
    CHECK(lv_dropdown_get_option_count(after) == 2);
    CHECK(lv_dropdown_get_selected(after) == 1);
    settings.clear_nozzle_flow(0);
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead settings: every head's card is titled in one style",
                 "[toolhead_settings][nozzle_size]") {
    // The tool table names only head 0, as a two-extruder printer without a tool for
    // each extruder does: the cards must not mix a named head with a bare extruder.
    auto& tools = ToolState::instance();
    tools.deinit_subjects();
    tools.init_subjects(false);
    ToolTopology topo;
    topo.tool_count = 1;
    topo.active_tool = 0;
    topo.tool_to_slot = {0};
    topo.tool_extruder = {"extruder"};
    tools.set_ams_topology(topo);
    helix::ui::UpdateQueue::instance().drain();

    open({"extruder", "extruder1"},
         {{"extruder", {{"nozzle_diameter", 0.4}}}, {"extruder1", {{"nozzle_diameter", 0.4}}}});
    const auto title = [](const char* head) {
        lv_obj_t* card = lv_obj_find_by_name(lv_screen_active(), head);
        lv_obj_t* header = card ? lv_obj_find_by_name(card, "setting_group_header") : nullptr;
        std::string text = header ? helix::test::subtree_text(header) : std::string();
        text.erase(std::remove_if(text.begin(), text.end(),
                                  [](unsigned char c) { return std::isdigit(c) != 0; }),
                   text.end());
        return text;
    };
    const std::string first = title("head_0");
    REQUIRE_FALSE(first.empty());
    CHECK(first == title("head_1"));
    tools.deinit_subjects();
}

namespace {

/// Picks 0.6 mm in head_0's size dropdown.
void pick_06() {
    lv_obj_t* card = lv_obj_find_by_name(lv_screen_active(), "head_0");
    lv_obj_t* row = card ? lv_obj_find_by_name(card, "size_row") : nullptr;
    lv_obj_t* dd = row ? lv_obj_find_by_name(row, "dropdown") : nullptr;
    REQUIRE(dd != nullptr);
    lv_dropdown_set_selected(dd, 5); // 0.6 mm
    lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
}

/// Picks 0.6 mm; its confirmation is up when this returns.
void ask_06() {
    pick_06();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
}

void answer_change() {
    helix::test::answer_top_modal("btn_primary");
    helix::ui::UpdateQueue::instance().drain();
}

void pick_and_confirm_06() {
    ask_06();
    answer_change();
}

/// The printer starts (or pauses) a job while a confirmation is open.
void job_starts(const char* state) {
    get_printer_state().update_from_status(
        {{"print_stats", {{"state", state}, {"filename", "part.gcode"}}}});
    helix::ui::UpdateQueue::instance().drain();
}

void job_ends() {
    get_printer_state().update_from_status(
        {{"print_stats", {{"state", "standby"}, {"filename", ""}}}});
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead settings: a confirmed config change is written to printer.cfg",
                 "[toolhead_settings][nozzle_size]") {
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, get_printer_state());
    api.set_config_files(
        {{"printer.cfg", "[printer]\nkinematics: corexy\n[extruder]\nnozzle_diameter: 0.4\n"}});
    helix::MoonrakerClientTestAccess::force_connection_state(client,
                                                             helix::ConnectionState::CONNECTED);
    helix::http::HttpExecutor::fast().start();
    set_moonraker_api(&api);

    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}});
    pick_and_confirm_06();

    const auto written = [&api]() {
        const auto cfg = api.get_uploaded_config("printer.cfg");
        return cfg && cfg->find("nozzle_diameter: 0.6") != std::string::npos;
    };
    CHECK(wait_until(written, 5000));

    set_moonraker_api(nullptr);
    StaticPanelRegistry::instance().destroy_all();
    helix::ui::UpdateQueue::instance().drain();
}

namespace {

bool tree_has_text(lv_obj_t* obj, const std::string& needle) {
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const char* text = lv_label_get_text(obj);
        if (text && std::string(text).find(needle) != std::string::npos) {
            return true;
        }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        if (tree_has_text(lv_obj_get_child(obj, i), needle)) {
            return true;
        }
    }
    return false;
}

bool toast_says(const std::string& needle) {
    return tree_has_text(lv_layer_top(), needle) || tree_has_text(lv_layer_sys(), needle) ||
           tree_has_text(lv_screen_active(), needle);
}

constexpr const char* kKalicoCfg =
    "[printer]\nkinematics: corexy\n[extruder]\nnozzle_diameter: 0.4\n";
constexpr const char* kKalicoCommand = "SET_NOZZLE_DIAMETER EXTRUDER=extruder DIAMETER=0.6";

bool sent_gcode(const MoonrakerClientMock& client, const std::string& gcode) {
    const auto& history = client.gcode_script_history();
    return std::find(history.begin(), history.end(), gcode) != history.end();
}

struct KalicoRun {
    MoonrakerClientMock client;
    MoonrakerAPIMock api;
    KlippyState klippy_before = KlippyState::READY;
    KalicoRun() : api(client, get_printer_state()) {
        api.set_config_files({{"printer.cfg", kKalicoCfg}});
        client.connect("ws://mock/websocket", []() {}, []() {});
        klippy_before = static_cast<KlippyState>(
            lv_subject_get_int(get_printer_state().network_state().get_klippy_state_subject()));
        get_printer_state().set_klippy_state_sync(KlippyState::READY);
        helix::http::HttpExecutor::fast().start();
        set_moonraker_api(&api);
        helix::nozzle_size::set_size_command_state(helix::nozzle_size::CommandProbe::Present);
    }
    ~KalicoRun() {
        set_moonraker_api(nullptr);
        client.disconnect();
        get_printer_state().set_klippy_state_sync(klippy_before);
        StaticPanelRegistry::instance().destroy_all();
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead settings: on Kalico the size is saved and then sent with no question",
                 "[toolhead_settings][nozzle_size]") {
    KalicoRun run;
    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}}, true);
    pick_06();

    // No confirmation: nothing restarts.
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(wait_until([&run]() { return sent_gcode(run.client, kKalicoCommand); }, 5000));
    const auto cfg = run.api.get_uploaded_config("printer.cfg");
    REQUIRE(cfg.has_value());
    CHECK(cfg->find("nozzle_diameter: 0.6") != std::string::npos);
    // The write is first and complete when the command goes out, and no restart follows.
    CHECK(run.api.transfers_mock().config_uploads().size() == 1);
    CHECK_FALSE(sent_gcode(run.client, "RESTART"));
    CHECK_FALSE(sent_gcode(run.client, "FIRMWARE_RESTART"));
}

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead settings: on Kalico a print that starts during the save gets no command",
                 "[toolhead_settings][nozzle_size]") {
    KalicoRun run;
    ToastManager::instance().init();
    run.api.transfers_mock().mock_hold_config_uploads();
    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}}, true);
    pick_06();
    REQUIRE(
        wait_until([&run]() { return run.api.transfers_mock().held_config_uploads() == 1; }, 5000));
    job_starts("printing");
    run.api.transfers_mock().release_held_config_uploads();

    CHECK(wait_until(
        []() {
            helix::ui::UpdateQueue::instance().drain();
            return toast_says("saved and takes effect at the next Klipper restart");
        },
        5000));
    CHECK_FALSE(sent_gcode(run.client, kKalicoCommand));
    job_ends();
}

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead settings: a shut-down Klippy refuses the change before any question",
                 "[toolhead_settings][nozzle_size]") {
    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}});
    get_printer_state().set_klippy_state_sync(KlippyState::SHUTDOWN);
    pick_06();
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    get_printer_state().set_klippy_state_sync(KlippyState::READY);
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead settings: on Kalico a failed save sends nothing",
                 "[toolhead_settings][nozzle_size]") {
    KalicoRun run;
    run.api.transfers_mock().set_config_upload_error("printer.cfg",
                                                     MoonrakerError::unknown("disk full"));
    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}}, true);
    pick_06();

    CHECK(
        wait_until([&run]() { return !run.api.transfers_mock().config_uploads().empty(); }, 5000));
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(50);
    CHECK_FALSE(sent_gcode(run.client, kKalicoCommand));
}

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead settings: on Kalico a refused command leaves the saved size, no restart",
                 "[toolhead_settings][nozzle_size]") {
    KalicoRun run;
    ToastManager::instance().init();
    run.client.fail_next("printer.gcode.script");
    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}}, true);
    pick_06();

    CHECK(
        wait_until([&run]() { return !run.api.transfers_mock().config_uploads().empty(); }, 5000));
    CHECK(wait_until(
        []() {
            helix::ui::UpdateQueue::instance().drain();
            return toast_says("saved and takes effect at the next Klipper restart");
        },
        5000));
    // Not reverted, not restarted.
    const auto cfg = run.api.get_uploaded_config("printer.cfg");
    REQUIRE(cfg.has_value());
    CHECK(cfg->find("nozzle_diameter: 0.6") != std::string::npos);
    CHECK(run.api.transfers_mock().config_uploads().size() == 1);
    CHECK_FALSE(sent_gcode(run.client, "RESTART"));
    CHECK_FALSE(sent_gcode(run.client, "FIRMWARE_RESTART"));
}

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead settings: a confirmed change on a printer with the command sends it",
                 "[toolhead_settings][nozzle_size]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::CREALITY_K2_PLUS);
    auto& state = get_printer_state();
    state.init_subjects(false);
    const auto klippy_before = static_cast<KlippyState>(
        lv_subject_get_int(state.network_state().get_klippy_state_subject()));
    state.set_klippy_state_sync(KlippyState::READY);
    MoonrakerAPI api(client, state);
    client.connect("ws://mock/websocket", []() {}, []() {});
    helix::nozzle_size::probe_size_command(client);
    REQUIRE(helix::nozzle_size::size_command_state() == helix::nozzle_size::CommandProbe::Present);
    set_moonraker_api(&api);
    REQUIRE(client.impl().fitted_nozzle(0).diameter_mm == Catch::Approx(0.4));

    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}});
    pick_and_confirm_06();

    CHECK(wait_until([&client]() { return client.impl().fitted_nozzle(0).diameter_mm == 0.6; },
                     5000));

    set_moonraker_api(nullptr);
    helix::nozzle_size::set_size_command_state(helix::nozzle_size::CommandProbe::Unknown);
    client.disconnect();
    state.set_klippy_state_sync(klippy_before);
}

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead settings: a job that starts while the dialog is open stops the change",
                 "[toolhead_settings][nozzle_size]") {
    const char* job = GENERATE("printing", "paused");
    CAPTURE(job);
    SECTION("a config change") {
        MoonrakerClientMock client;
        MoonrakerAPIMock api(client, get_printer_state());
        api.set_config_files(
            {{"printer.cfg", "[printer]\nkinematics: corexy\n[extruder]\nnozzle_diameter: 0.4\n"}});
        helix::MoonrakerClientTestAccess::force_connection_state(client,
                                                                 helix::ConnectionState::CONNECTED);
        helix::http::HttpExecutor::fast().start();
        set_moonraker_api(&api);

        open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}});
        ask_06();
        job_starts(job);
        answer_change();

        const auto written = [&api]() {
            const auto cfg = api.get_uploaded_config("printer.cfg");
            return cfg && cfg->find("nozzle_diameter: 0.6") != std::string::npos;
        };
        CHECK_FALSE(wait_until(written, 600));

        job_ends();
        set_moonraker_api(nullptr);
        StaticPanelRegistry::instance().destroy_all();
        helix::ui::UpdateQueue::instance().drain();
    }
    SECTION("the printer's own command") {
        MoonrakerClientMock client(MoonrakerClientMock::PrinterType::CREALITY_K2_PLUS);
        auto& state = get_printer_state();
        state.init_subjects(false);
        const auto klippy_before = static_cast<KlippyState>(
            lv_subject_get_int(state.network_state().get_klippy_state_subject()));
        state.set_klippy_state_sync(KlippyState::READY);
        MoonrakerAPI api(client, state);
        client.connect("ws://mock/websocket", []() {}, []() {});
        helix::nozzle_size::probe_size_command(client);
        set_moonraker_api(&api);

        open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}});
        ask_06();
        job_starts(job);
        answer_change();

        CHECK_FALSE(wait_until(
            [&client]() { return client.impl().fitted_nozzle(0).diameter_mm == 0.6; }, 600));

        job_ends();
        set_moonraker_api(nullptr);
        client.disconnect();
        state.set_klippy_state_sync(klippy_before);
    }
}

TEST_CASE_METHOD(
    ToolheadFixture,
    "toolhead settings: a dialog for the printer's command never becomes a config rewrite",
    "[toolhead_settings][nozzle_size]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::CREALITY_K2_PLUS);
    auto& state = get_printer_state();
    state.init_subjects(false);
    const auto klippy_before = static_cast<KlippyState>(
        lv_subject_get_int(state.network_state().get_klippy_state_subject()));
    state.set_klippy_state_sync(KlippyState::READY);
    MoonrakerAPIMock api(client, state);
    api.set_config_files(
        {{"printer.cfg", "[printer]\nkinematics: corexy\n[extruder]\nnozzle_diameter: 0.4\n"}});
    helix::MoonrakerClientTestAccess::force_connection_state(client,
                                                             helix::ConnectionState::CONNECTED);
    helix::http::HttpExecutor::fast().start();
    client.connect("ws://mock/websocket", []() {}, []() {});
    helix::nozzle_size::probe_size_command(client);
    set_moonraker_api(&api);

    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}});
    ask_06();
    // The printer stops offering the command while the dialog is open.
    helix::nozzle_size::set_size_command_state(helix::nozzle_size::CommandProbe::Absent);
    answer_change();

    const auto written = [&api]() {
        const auto cfg = api.get_uploaded_config("printer.cfg");
        return cfg && cfg->find("nozzle_diameter: 0.6") != std::string::npos;
    };
    CHECK_FALSE(wait_until(written, 600));
    CHECK(client.impl().fitted_nozzle(0).diameter_mm == Catch::Approx(0.4));

    set_moonraker_api(nullptr);
    client.disconnect();
    state.set_klippy_state_sync(klippy_before);
    StaticPanelRegistry::instance().destroy_all();
    helix::ui::UpdateQueue::instance().drain();
}

namespace {

/// The configured style and head colors for one case, put back on the way out.
struct HeadLook {
    explicit HeadLook(helix::ToolheadStyle style) {
        SettingsManager::instance().set_toolhead_style(style);
        SettingsManager::instance().set_toolhead_colors("extruder", {});
    }
    ~HeadLook() {
        SettingsManager::instance().set_toolhead_colors("extruder", {});
        SettingsManager::instance().set_toolhead_style(helix::ToolheadStyle::AUTO);
    }
};

lv_obj_t* in_head(const char* head, const char* name) {
    lv_obj_t* card = lv_obj_find_by_name(lv_screen_active(), head);
    return card ? lv_obj_find_by_name(card, name) : nullptr;
}

bool shown(lv_obj_t* obj) {
    return obj && !lv_obj_is_hidden(obj);
}

} // namespace

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead settings: a printed head offers its colors, one swatch per region",
                 "[toolhead_settings][toolhead-art]") {
    HeadLook look(helix::ToolheadStyle::STEALTHBURNER);
    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}});
    CHECK(shown(in_head("head_0", "colors_row")));
    CHECK(shown(in_head("head_0", "color_main_row")));
    CHECK(shown(in_head("head_0", "color_accent_row")));
    // The Stealthburner paints no panels.
    CHECK_FALSE(shown(in_head("head_0", "color_panels_row")));
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead settings: a stock head has no colors to pick",
                 "[toolhead_settings][toolhead-art]") {
    HeadLook look(helix::ToolheadStyle::BAMBU);
    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}});
    REQUIRE(in_head("head_0", "colors_row") != nullptr);
    CHECK_FALSE(shown(in_head("head_0", "colors_row")));
    CHECK_FALSE(shown(in_head("head_0", "color_main_row")));
    CHECK_FALSE(shown(in_head("head_0", "color_accent_row")));
}

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead settings: a preset saves the head's colors and its swatches follow",
                 "[toolhead_settings][toolhead-art]") {
    HeadLook look(helix::ToolheadStyle::STEALTHBURNER);
    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}});
    const auto pick = [](int option) {
        lv_obj_t* row = in_head("head_0", "colors_row");
        lv_obj_t* dd = row ? lv_obj_find_by_name(row, "dropdown") : nullptr;
        REQUIRE(dd != nullptr);
        lv_dropdown_set_selected(dd, static_cast<uint32_t>(option));
        lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    };
    const helix::UnitColorPreset& preset = helix::unit_color_presets().front();
    pick(1);
    CHECK(SettingsManager::instance().get_toolhead_colors("extruder") == preset.colors());
    lv_obj_t* swatch = in_head("head_0", "color_accent_swatch");
    REQUIRE(swatch != nullptr);
    CHECK(lv_color_to_u32(helix::ui::swatch_color_of(swatch)) ==
          lv_color_to_u32(lv_color_hex(preset.accent)));
    lv_obj_t* row = in_head("head_0", "colors_row");
    CHECK(lv_dropdown_get_selected(lv_obj_find_by_name(row, "dropdown")) == 1);

    // Original returns the head to the drawing's own colors.
    pick(0);
    CHECK(SettingsManager::instance().get_toolhead_colors("extruder").empty());
}

namespace {

lv_obj_t* on_screen(const char* name) {
    for (lv_obj_t* root : {lv_layer_top(), lv_screen_active(), lv_layer_sys()}) {
        if (lv_obj_t* obj = lv_obj_find_by_name(root, name))
            return obj;
    }
    return nullptr;
}

int colors_option(const char* head) {
    lv_obj_t* row = in_head(head, "colors_row");
    lv_obj_t* dd = row ? lv_obj_find_by_name(row, "dropdown") : nullptr;
    return dd ? static_cast<int>(lv_dropdown_get_selected(dd)) : -1;
}

void choose_colors(const char* head, int option) {
    lv_obj_t* row = in_head(head, "colors_row");
    lv_obj_t* dd = row ? lv_obj_find_by_name(row, "dropdown") : nullptr;
    REQUIRE(dd != nullptr);
    lv_dropdown_set_selected(dd, static_cast<uint32_t>(option));
    lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(ToolheadFixture, "toolhead settings: a swatch pick saves only that head's region",
                 "[toolhead_settings][toolhead-art]") {
    HeadLook look(helix::ToolheadStyle::STEALTHBURNER);
    SettingsManager::instance().set_toolhead_colors("extruder1", {});
    open({"extruder", "extruder1"},
         {{"extruder", {{"nozzle_diameter", 0.4}}}, {"extruder1", {{"nozzle_diameter", 0.4}}}});
    const auto click_swatch = [this] {
        lv_obj_t* swatch = in_head("head_1", "color_accent_swatch");
        REQUIRE(swatch != nullptr);
        lv_obj_send_event(swatch, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    };
    const auto done = [this] {
        lv_obj_t* button = on_screen("cpm_done");
        REQUIRE(button != nullptr);
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    };

    // Done on the color the swatch opened with saves nothing.
    click_swatch();
    done();
    CHECK(SettingsManager::instance().get_toolhead_colors("extruder1").empty());

    click_swatch();
    helix::ui::ColorPickerView* picker = helix::ui::ColorPickerView::active();
    REQUIRE(picker != nullptr);
    picker->pick_cell(10);
    const uint32_t picked = picker->color();
    done();
    const helix::UnitColors saved = SettingsManager::instance().get_toolhead_colors("extruder1");
    CHECK(saved.accent == picked);
    CHECK_FALSE(saved.main.has_value());
    CHECK_FALSE(saved.panels.has_value());
    // The other head keeps its own colors.
    CHECK(SettingsManager::instance().get_toolhead_colors("extruder").empty());
    CHECK(colors_option("head_1") == helix::unit_color_option_count() - 1);
    CHECK(colors_option("head_0") == 0);
    SettingsManager::instance().set_toolhead_colors("extruder1", {});
}

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead settings: Custom saves nothing and lasts only while the page is open",
                 "[toolhead_settings][toolhead-art]") {
    HeadLook look(helix::ToolheadStyle::STEALTHBURNER);
    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}});
    const int custom = helix::unit_color_option_count() - 1;
    choose_colors("head_0", custom);
    CHECK(SettingsManager::instance().get_toolhead_colors("extruder").empty());
    CHECK(colors_option("head_0") == custom);

    // The next printer's page, or this one opened again, starts from what is saved.
    NavigationManager::instance().go_back();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);
    open({"extruder"}, {{"extruder", {{"nozzle_diameter", 0.4}}}});
    CHECK(colors_option("head_0") == 0);
}

// A long press on a head's drawing opens that head's Colors row

namespace {

const std::vector<std::string> kFourHeads = {"extruder", "extruder1", "extruder2", "extruder3"};
const nlohmann::json kFourSizes = {{"extruder", {{"nozzle_diameter", 0.4}}},
                                   {"extruder1", {{"nozzle_diameter", 0.4}}},
                                   {"extruder2", {{"nozzle_diameter", 0.4}}},
                                   {"extruder3", {{"nozzle_diameter", 0.4}}}};

/// Whether head @p head's Colors row stands inside the page's visible area.
bool colors_row_in_view(const char* head) {
    lv_obj_t* root = helix::settings::get_toolhead_settings_overlay().get_root();
    lv_obj_t* row = in_head(head, "colors_row");
    if (!root || lv_obj_is_hidden(root) || !row)
        return false;
    lv_obj_t* list = lv_obj_find_by_name(root, "toolhead_cards");
    lv_obj_t* view = list ? lv_obj_get_parent(list) : nullptr;
    if (!view)
        return false;
    lv_area_t r, v;
    lv_obj_get_coords(row, &r);
    lv_obj_get_coords(view, &v);
    return r.y1 >= v.y1 && r.y2 <= v.y2;
}

/// Lets the page's deferred open and its first layout run.
void settle() {
    helix::ui::UpdateQueue::instance().drain();
    UITest::advance_ms(300);
    helix::ui::UpdateQueue::instance().drain();
}

bool page_up() {
    lv_obj_t* root = helix::settings::get_toolhead_settings_overlay().get_root();
    return root && !lv_obj_is_hidden(root);
}

/// Holds the pointer at (@p x, @p y) long enough to long-press, then lets go.
void hold_at(int32_t x, int32_t y) {
    REQUIRE(UITest::press_at(x, y));
    UITest::advance_ms(1500);
    // The test pump runs no input read timer: a read on the same spot sees the hold.
    REQUIRE(UITest::move_to(x, y));
    REQUIRE(UITest::release());
    helix::ui::UpdateQueue::instance().drain();
}

void tap_at(int32_t x, int32_t y) {
    REQUIRE(UITest::click_at(x, y));
    UITest::advance_ms(40);
}

/// Makes the tool with extruder index @p index the active one for a case, and puts the
/// single-head state back on the way out.
struct ScopedActiveTool {
    explicit ScopedActiveTool(int index) {
        auto& tools = helix::ToolState::instance();
        tools.deinit_subjects();
        tools.init_subjects(/*register_xml=*/false);
        helix::PrinterDiscovery hw;
        hw.parse_objects(
            nlohmann::json::array({"extruder", "extruder1", "extruder2", "extruder3"}));
        tools.init_tools(hw);
        tools.set_backend_active_tool(index);
        REQUIRE(tools.active_tool() != nullptr);
        REQUIRE(tools.active_tool()->extruder_name.value_or("") ==
                (index == 0 ? std::string("extruder") : "extruder" + std::to_string(index)));
    }
    ~ScopedActiveTool() {
        auto& tools = helix::ToolState::instance();
        tools.clear_backend_active_tool();
        tools.deinit_subjects();
        tools.init_subjects(/*register_xml=*/false);
        tools.init_tools(helix::PrinterDiscovery{});
    }
};

struct HeadTaps {
    std::vector<int> toolheads;
};
void on_head_tap(int slot, void* user_data) {
    static_cast<HeadTaps*>(user_data)->toolheads.push_back(slot);
}
void on_lane_tap(int, void*) {}

/// A four-head tool changer's path canvas, filling the screen's top left.
struct ParallelCanvas {
    lv_obj_t* canvas;
    HeadTaps taps;
    explicit ParallelCanvas(lv_obj_t* parent) {
        canvas = ui_filament_path_canvas_create(parent);
        lv_obj_set_pos(canvas, 0, 0);
        lv_obj_set_size(canvas, 400, 400);
        ui_filament_path_canvas_set_slot_count(canvas, 4);
        ui_filament_path_canvas_set_slot_width(canvas, 100);
        ui_filament_path_canvas_set_slot_overlap(canvas, 0);
        ui_filament_path_canvas_set_topology(canvas,
                                             static_cast<int>(helix::PathTopology::PARALLEL));
        ui_filament_path_canvas_set_slot_callback(canvas, on_lane_tap, nullptr);
        helix::ui::filament_path_canvas_set_toolhead_callback(canvas, on_head_tap, &taps);
        ui_filament_path_canvas_set_head_extruders(canvas, kFourHeads);
        lv_obj_update_layout(parent);
        UITest::advance_ms(120);
    }
    ~ParallelCanvas() {
        lv_obj_delete(canvas);
    }
    /// The middle of head @p slot's glyph and the tube above it.
    lv_point_t head(int slot) const {
        using namespace helix::ui::fpath;
        const FilamentPathData* d = get_data(canvas);
        const BaseGeometry g = compute_base_geometry(canvas, d);
        const ParallelRows rows = parallel_rows(*d, g);
        const int32_t x = g.slot_x[slot];
        const helix::ui::GlyphBounds b =
            toolhead_glyph_bounds(x + path_toolhead_inlet(rows.toolhead_y, rows.tool_scale).dx,
                                  rows.toolhead_y, rows.tool_scale);
        return {x, (b.top + b.bottom) / 2};
    }
    lv_point_t tube(int slot) const {
        using namespace helix::ui::fpath;
        const FilamentPathData* d = get_data(canvas);
        const BaseGeometry g = compute_base_geometry(canvas, d);
        return {g.slot_x[slot], parallel_rows(*d, g).sensor_y - 2};
    }
};

} // namespace

TEST_CASE_METHOD(ToolheadFixture, "head colors: open_head_colors shows the named head's row",
                 "[toolhead_settings][toolhead-art]") {
    HeadLook look(helix::ToolheadStyle::STEALTHBURNER);
    configure(kFourHeads, kFourSizes);
    SECTION("the last head") {
        REQUIRE(helix::settings::open_head_colors("extruder3"));
        settle();
        CHECK(colors_row_in_view("head_3"));
        CHECK_FALSE(colors_row_in_view("head_0"));
    }
    SECTION("no name is the active tool's head") {
        REQUIRE(helix::settings::open_head_colors(""));
        settle();
        CHECK(page_up());
    }
    SECTION("an extruder the printer does not list opens nothing") {
        CHECK_FALSE(helix::settings::open_head_colors("extruder9"));
        settle();
        CHECK_FALSE(page_up());
    }
    SECTION("a stock head has no colors to open") {
        SettingsManager::instance().set_toolhead_style(helix::ToolheadStyle::BAMBU);
        CHECK_FALSE(helix::settings::open_head_colors("extruder1"));
        CHECK_FALSE(page_up());
    }
}

TEST_CASE_METHOD(ToolheadFixture,
                 "head colors: a hold on a tool changer's head opens that head's colors",
                 "[toolhead_settings][toolhead-art][hit_test]") {
    HeadLook look(helix::ToolheadStyle::STEALTHBURNER);
    configure(kFourHeads, kFourSizes);
    UITest::init(lv_screen_active());
    ParallelCanvas path(lv_screen_active());

    SECTION("head 3") {
        const lv_point_t p = path.head(3);
        hold_at(p.x, p.y);
        settle();
        CHECK(colors_row_in_view("head_3"));
        CHECK_FALSE(colors_row_in_view("head_0"));
        // The hold is not also a tap that changes tool.
        CHECK(path.taps.toolheads.empty());
    }
    SECTION("head 1") {
        const lv_point_t p = path.head(1);
        hold_at(p.x, p.y);
        settle();
        CHECK(page_up());
        CHECK(colors_row_in_view("head_1"));
    }
    SECTION("a hold on a tube is not a head's") {
        const lv_point_t p = path.tube(2);
        hold_at(p.x, p.y);
        CHECK_FALSE(page_up());
    }
    SECTION("a hold on a stock head ends in its tap") {
        SettingsManager::instance().set_toolhead_style(helix::ToolheadStyle::BAMBU);
        const lv_point_t p = path.head(2);
        hold_at(p.x, p.y);
        CHECK_FALSE(page_up());
        CHECK(path.taps.toolheads == std::vector<int>{2});
    }
    SECTION("a lane's head opens the extruder it is mapped to, not its lane number") {
        ui_filament_path_canvas_set_head_extruders(
            path.canvas, {"extruder2", "extruder1", "extruder", "extruder3"});
        const lv_point_t p = path.head(0);
        hold_at(p.x, p.y);
        settle();
        CHECK(colors_row_in_view("head_2"));
        CHECK_FALSE(colors_row_in_view("head_0"));
    }
    SECTION("a head whose extruder is unknown opens nothing and the hold ends in its tap") {
        ui_filament_path_canvas_set_head_extruders(path.canvas,
                                                   {"extruder", "", "extruder2", "extruder3"});
        const lv_point_t p = path.head(1);
        hold_at(p.x, p.y);
        settle();
        CHECK_FALSE(page_up());
        CHECK(path.taps.toolheads == std::vector<int>{1});
    }
    SECTION("a short tap keeps its action") {
        const lv_point_t p = path.head(2);
        tap_at(p.x, p.y);
        CHECK_FALSE(page_up());
        CHECK(path.taps.toolheads == std::vector<int>{2});
    }
    UITest::cleanup();
}

TEST_CASE_METHOD(ToolheadFixture, "head colors: a hold on a single head opens the active head's",
                 "[toolhead_settings][toolhead-art][hit_test]") {
    HeadLook look(helix::ToolheadStyle::STEALTHBURNER);
    configure(kFourHeads, kFourSizes);
    UITest::init(lv_screen_active());
    lv_obj_t* canvas = ui_filament_path_canvas_create(lv_screen_active());
    lv_obj_set_pos(canvas, 0, 0);
    lv_obj_set_size(canvas, 400, 400);
    ui_filament_path_canvas_set_slot_count(canvas, 4);
    ui_filament_path_canvas_set_slot_width(canvas, 100);
    ui_filament_path_canvas_set_topology(canvas, static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_toolhead_sensor(canvas, true, true);
    lv_obj_update_layout(lv_screen_active());
    process_lvgl(60);
    lv_area_t head;
    REQUIRE(ui_filament_path_canvas_get_toolhead_box(canvas, &head));

    SECTION("on the head") {
        hold_at((head.x1 + head.x2) / 2, (head.y1 + head.y2) / 2);
        settle();
        CHECK(colors_row_in_view("head_0"));
    }
    SECTION("off the head") {
        hold_at(head.x1 - 60, head.y1 - 60);
        settle();
        CHECK_FALSE(page_up());
    }
    SECTION("the head drawn is the active tool's") {
        ScopedActiveTool active(3);
        hold_at((head.x1 + head.x2) / 2, (head.y1 + head.y2) / 2);
        settle();
        CHECK(colors_row_in_view("head_3"));
        CHECK_FALSE(colors_row_in_view("head_0"));
    }
    lv_obj_delete(canvas);
    UITest::cleanup();
}

namespace {

/// The overview's bypass spool, placed over @p canvas the way the panel places it: a card
/// with its captions in the canvas's parent, at the canvas's bypass anchor.
helix::ui::BypassSpoolWidgets add_bypass_over(lv_obj_t* canvas) {
    lv_obj_t* area = lv_obj_get_parent(canvas);
    auto widgets = helix::ui::bypass_spool_create(area, nullptr, nullptr);
    ui_system_path_canvas_set_bypass(canvas, true, false, 0x888888);
    helix::ui::bypass_spool_set_visible(widgets, true);
    helix::ui::bypass_spool_set_material(widgets, "PLA");
    lv_obj_update_layout(area);
    int32_t cx = 0, cy = 0;
    REQUIRE(ui_system_path_canvas_get_bypass_merge_pos(canvas, &cx, &cy));
    lv_area_t parent_abs;
    lv_obj_get_content_coords(area, &parent_abs);
    helix::ui::bypass_spool_set_position(widgets, cx - parent_abs.x1, cy - parent_abs.y1);
    lv_obj_update_layout(area);
    REQUIRE(widgets.valid());
    REQUIRE_FALSE(lv_obj_is_hidden(widgets.box.get()));
    return widgets;
}

} // namespace

TEST_CASE_METHOD(ToolheadFixture, "head colors: a hold on the overview's tool row opens that head",
                 "[toolhead_settings][toolhead-art][hit_test]") {
    using namespace helix::ui::syspath;
    HeadLook look(helix::ToolheadStyle::STEALTHBURNER);
    configure(kFourHeads, kFourSizes);
    UITest::init(lv_screen_active());
    // The panel's drawing area holds the canvas and, when the printer has one, the bypass card.
    const bool with_bypass = GENERATE(false, true);
    CAPTURE(with_bypass);
    lv_obj_t* area = lv_obj_create(lv_screen_active());
    lv_obj_set_pos(area, 0, 0);
    lv_obj_set_size(area, 600, 400);
    lv_obj_t* canvas = ui_system_path_canvas_create(area);
    lv_obj_set_pos(canvas, 0, 0);
    lv_obj_set_size(canvas, 600, 400);
    ui_system_path_canvas_set_unit_count(canvas, 1);
    ui_system_path_canvas_set_unit_x(canvas, 0, 300);
    ui_system_path_canvas_set_unit_topology(canvas, 0, 1);
    ui_system_path_canvas_set_unit_tools(canvas, 0, 4, 0);
    ui_system_path_canvas_set_total_tools(canvas, 4);
    ui_system_path_canvas_set_tool_extruders(canvas, kFourHeads);
    lv_obj_update_layout(lv_screen_active());
    process_lvgl(60);
    helix::ui::BypassSpoolWidgets bypass;
    if (with_bypass)
        bypass = add_bypass_over(canvas);

    const SystemPathData* data = system_path_data(canvas);
    REQUIRE(data != nullptr);
    lv_area_t coords;
    lv_obj_get_coords(canvas, &coords);
    const SysLayout L = compute_sys_layout(*data, coords);
    REQUIRE(L.multi_tool);
    const auto head_point = [&](int t) {
        const int32_t x =
            calc_tool_x(t, 4, L.x_off, L.width) +
            helix::ui::toolhead_inlet(data->toolhead_style, L.tools_y, L.tool_scale).dx;
        const helix::ui::GlyphBounds b =
            helix::ui::toolhead_bounds(data->toolhead_style, x, L.tools_y, L.tool_scale);
        return lv_point_t{(b.left + b.right) / 2, (b.top + b.bottom) / 2};
    };

    SECTION("head 2") {
        const lv_point_t p = head_point(2);
        hold_at(p.x, p.y);
        settle();
        CHECK(colors_row_in_view("head_2"));
        CHECK_FALSE(colors_row_in_view("head_0"));
    }
    SECTION("past every head") {
        hold_at(L.x_off + 2, L.entry_y);
        settle();
        CHECK_FALSE(page_up());
    }
    lv_obj_delete(area);
    UITest::cleanup();
}

TEST_CASE_METHOD(ToolheadFixture,
                 "head colors: a hold on the Filament panel's head opens the active head's",
                 "[toolhead_settings][toolhead-art][hit_test]") {
    HeadLook look(helix::ToolheadStyle::STEALTHBURNER);
    configure(kFourHeads, kFourSizes);
    UITest::init(lv_screen_active());
    helix::ui::register_filament_motion_glyph_widget();
    lv_obj_t* glyph =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "filament_motion_glyph", nullptr));
    REQUIRE(glyph != nullptr);
    lv_obj_set_pos(glyph, 0, 0);
    lv_obj_set_size(glyph, 120, 300);
    lv_obj_update_layout(lv_screen_active());
    UITest::advance_ms(60);
    lv_area_t box;
    lv_obj_get_content_coords(glyph, &box);
    const auto L = helix::ui::filament_motion_glyph_layout(
        SettingsManager::instance().get_effective_toolhead_style(), box);
    const helix::ui::GlyphBounds head = helix::ui::toolhead_bounds(
        SettingsManager::instance().get_effective_toolhead_style(), L.head_x, L.nozzle_y, L.scale);

    SECTION("on the head") {
        hold_at((head.left + head.right) / 2, (head.top + head.bottom) / 2);
        settle();
        CHECK(colors_row_in_view("head_0"));
    }
    SECTION("on the column above it") {
        hold_at(L.column_x, box.y1 + 4);
        settle();
        CHECK_FALSE(page_up());
    }
    SECTION("the head drawn is the active tool's") {
        ScopedActiveTool active(3);
        hold_at((head.left + head.right) / 2, (head.top + head.bottom) / 2);
        settle();
        CHECK(colors_row_in_view("head_3"));
        CHECK_FALSE(colors_row_in_view("head_0"));
    }
    lv_obj_delete(glyph);
    UITest::cleanup();
}

TEST_CASE_METHOD(ToolheadFixture,
                 "head colors: a hold on the overview's single nozzle opens the active head's",
                 "[toolhead_settings][toolhead-art][hit_test]") {
    using namespace helix::ui::syspath;
    HeadLook look(helix::ToolheadStyle::STEALTHBURNER);
    configure(kFourHeads, kFourSizes);
    ScopedActiveTool active(3);
    UITest::init(lv_screen_active());
    const bool with_bypass = GENERATE(false, true);
    CAPTURE(with_bypass);
    lv_obj_t* area = lv_obj_create(lv_screen_active());
    lv_obj_set_pos(area, 0, 0);
    lv_obj_set_size(area, 600, 400);
    lv_obj_t* canvas = ui_system_path_canvas_create(area);
    lv_obj_set_pos(canvas, 0, 0);
    lv_obj_set_size(canvas, 600, 400);
    ui_system_path_canvas_set_unit_count(canvas, 1);
    ui_system_path_canvas_set_unit_x(canvas, 0, 300);
    ui_system_path_canvas_set_unit_topology(canvas, 0, 1);
    ui_system_path_canvas_set_unit_tools(canvas, 0, 1, 0);
    ui_system_path_canvas_set_total_tools(canvas, 1);
    lv_obj_update_layout(lv_screen_active());
    process_lvgl(60);
    helix::ui::BypassSpoolWidgets bypass;
    if (with_bypass)
        bypass = add_bypass_over(canvas);

    const SystemPathData* data = system_path_data(canvas);
    REQUIRE(data != nullptr);
    lv_area_t coords;
    lv_obj_get_coords(canvas, &coords);
    const SysLayout L = compute_sys_layout(*data, coords);
    REQUIRE_FALSE(L.multi_tool);
    const int32_t x =
        L.center_x + helix::ui::toolhead_inlet(data->toolhead_style, L.nozzle_y, L.head_scale).dx;
    const helix::ui::GlyphBounds b =
        helix::ui::toolhead_bounds(data->toolhead_style, x, L.nozzle_y, L.head_scale);

    SECTION("on the nozzle") {
        hold_at((b.left + b.right) / 2, (b.top + b.bottom) / 2);
        settle();
        CHECK(colors_row_in_view("head_3"));
        CHECK_FALSE(colors_row_in_view("head_0"));
    }
    SECTION("off the nozzle") {
        hold_at(L.x_off + 2, L.entry_y);
        settle();
        CHECK_FALSE(page_up());
    }
    lv_obj_delete(area);
    UITest::cleanup();
}

TEST_CASE_METHOD(ToolheadFixture,
                 "head colors: a hold on a mixed path's heads opens each lane's extruder, the "
                 "shared one the active tool's",
                 "[toolhead_settings][toolhead-art][hit_test]") {
    using namespace helix::ui::fpath;
    HeadLook look(helix::ToolheadStyle::STEALTHBURNER);
    configure(kFourHeads, kFourSizes);
    UITest::init(lv_screen_active());
    lv_obj_t* canvas = ui_filament_path_canvas_create(lv_screen_active());
    lv_obj_set_pos(canvas, 0, 0);
    lv_obj_set_size(canvas, 400, 400);
    ui_filament_path_canvas_set_slot_count(canvas, 4);
    ui_filament_path_canvas_set_slot_width(canvas, 100);
    ui_filament_path_canvas_set_slot_overlap(canvas, 0);
    ui_filament_path_canvas_set_topology(canvas, static_cast<int>(helix::PathTopology::MIXED));
    ui_filament_path_canvas_set_slot_hub_routed(canvas, 2, true);
    ui_filament_path_canvas_set_slot_hub_routed(canvas, 3, true);
    ui_filament_path_canvas_set_head_extruders(canvas,
                                               {"extruder2", "extruder1", "extruder", "extruder3"});
    lv_obj_update_layout(lv_screen_active());
    process_lvgl(60);

    const FilamentPathData* d = get_data(canvas);
    const BaseGeometry g = compute_base_geometry(canvas, d);
    const MixedFrame f = compute_mixed_frame(*d, g);
    REQUIRE(f.hub_count == 2);
    const auto head_point = [&](int32_t head_x) {
        const helix::ui::GlyphBounds b =
            helix::ui::toolhead_bounds(SettingsManager::instance().get_effective_toolhead_style(),
                                       head_x + path_toolhead_inlet(f.toolhead_y, f.tool_scale).dx,
                                       f.toolhead_y, f.tool_scale);
        return lv_point_t{(b.left + b.right) / 2, (b.top + b.bottom) / 2};
    };

    SECTION("a direct lane's head is its mapped extruder's") {
        const lv_point_t p = head_point(f.head_x[0]);
        hold_at(p.x, p.y);
        settle();
        CHECK(colors_row_in_view("head_2"));
        CHECK_FALSE(colors_row_in_view("head_0"));
    }
    SECTION("the shared head is the active tool's") {
        ScopedActiveTool active(3);
        const lv_point_t p = head_point(f.shared_head_x);
        hold_at(p.x, p.y);
        settle();
        CHECK(colors_row_in_view("head_3"));
        CHECK_FALSE(colors_row_in_view("head_0"));
    }
    lv_obj_delete(canvas);
    UITest::cleanup();
}

TEST_CASE_METHOD(ToolheadFixture, "head colors: a dropped open leaves no scroll for the next one",
                 "[toolhead_settings][toolhead-art]") {
    HeadLook look(helix::ToolheadStyle::STEALTHBURNER);
    configure(kFourHeads, kFourSizes);
    auto& overlay = helix::settings::get_toolhead_settings_overlay();
    REQUIRE(overlay.show_head_colors(lv_screen_active(), "extruder3"));
    // The page's tree is deleted before its queued open runs.
    REQUIRE(overlay.get_root() != nullptr);
    lv_obj_delete(overlay.get_root());
    helix::ui::UpdateQueue::instance().drain();
    UITest::advance_ms(300);
    REQUIRE(overlay.show(lv_screen_active()));
    settle();
    CHECK_FALSE(colors_row_in_view("head_3"));
}
