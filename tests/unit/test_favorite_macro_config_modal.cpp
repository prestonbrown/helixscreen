// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: instantiates the shipped ui_xml/favorite_macro_config_modal.xml through
//                 lv_xml_create() at run time and asserts on the real widget tree.
//                 ../test_fixtures.h pulls in include/printer_state.h,
//                 include/moonraker_api.h and include/theme_manager.h.
#include "ui_modal.h"

#include "../test_fixtures.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "config.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "device_display_name.h"
#include "favorite_macro_config_modal.h"
#include "favorite_macro_widget.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "macro_param_cache.h"
#include "macro_param_defaults.h"
#include "macro_param_modal.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "printer_discovery.h"
#if HELIX_HAS_IMAGE_ICONS
#include "ui_user_icons.h"

#include "../test_helpers/icon_test_images.h"
#include "../test_helpers/unique_temp_dir.h"
#include "favorite_macro_config.h"

#include <cstdint>
#include <filesystem>

#include "hv/json.hpp"
#endif

#include <map>
#include <memory>

#include "../catch_amalgamated.hpp"

using helix::favorite_macro_config_from_json;
using helix::favorite_macro_config_to_json;
using helix::FavoriteMacroConfig;

// Saved parameter defaults on the widget's run path

namespace {

/// True when the mock client ran a script containing @p needle.
bool widget_script_sent_containing(const MoonrakerClientMock& client, const std::string& needle) {
    for (const auto& script : client.gcode_script_history()) {
        if (script.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// A FavoriteMacroWidget attached to a bare host object, running against a mock
/// API. attach() tolerates missing named children (it warns and renders blank),
/// so no widget XML is needed to reach the run path.
class FavoriteMacroRunFixture : public XMLTestFixture {
  public:
    MoonrakerClientMock mock_client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI mock_api{mock_client, state()};
    IMoonrakerAPI* previous_api_ = nullptr;

    FavoriteMacroWidget widget{"run_test_widget"};
    lv_obj_t* host = nullptr;

    FavoriteMacroRunFixture() {
        previous_api_ = get_moonraker_api();
        set_moonraker_api(&mock_api);
        state().init_subjects(false);
        state().set_klippy_state_sync(helix::KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        helix::MacroParamCache::instance().clear();
    }

    ~FavoriteMacroRunFixture() override {
        set_moonraker_api(previous_api_);
        ModalStack::instance().clear();
        helix::MacroParamCache::instance().clear();
        mock_client.disconnect();
    }

    void attach_widget(bool require_confirmation) {
        widget.set_config({{"macro", "MY_MACRO"},
                           {"icon", ""},
                           {"color", 0},
                           {"require_confirmation", require_confirmation}});
        host = lv_obj_create(lv_screen_active());
        widget.attach(host, lv_screen_active());
    }
};

} // namespace

TEST_CASE_METHOD(FavoriteMacroRunFixture,
                 "favorite macro widget with confirmation off sends what was saved",
                 "[macro][favorite_config][wiring]") {
    struct Row {
        const char* name;
        bool known; ///< MY_MACRO is in configfile and declares TEMP
        std::map<std::string, std::string> saved;
        const char* sent;
    };
    const auto row = GENERATE(values<Row>({
        {"saved values", true, {{"TEMP", "210"}}, "MY_MACRO TEMP=210"},
        {"no record runs bare", true, {}, "MY_MACRO"},
        {"unknown macro's saved text", false, {{"PURGE", "1"}}, "MY_MACRO PURGE=1"},
    }));
    INFO(row.name);

    nlohmann::json cfg = nlohmann::json::object();
    if (row.known)
        cfg["gcode_macro MY_MACRO"]["gcode"] =
            "{% set TEMP = params.TEMP|default(200)|int %}\nG1 E10";
    helix::MacroParamCache::instance().populate_from_configfile(cfg, {"MY_MACRO"});
    if (!row.saved.empty()) {
        helix::MacroParamDefaultRecord record;
        record.values = row.saved;
        record.ask_for_params = false;
        helix::MacroParamDefaults::instance().set("MY_MACRO", record);
    }

    attach_widget(/*require_confirmation=*/false);
    widget.handle_clicked();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(widget_script_sent_containing(mock_client, row.sent));
    if (row.saved.empty())
        CHECK_FALSE(widget_script_sent_containing(mock_client, "MY_MACRO TEMP"));
    helix::MacroParamDefaults::instance().clear("MY_MACRO");
}

TEST_CASE_METHOD(FavoriteMacroRunFixture,
                 "favorite macro widget asking for an UNKNOWN macro prefills the free-form text",
                 "[macro][favorite_config][wiring]") {
    helix::MacroParamCache::instance().populate_from_configfile(nlohmann::json::object(),
                                                                {"MY_MACRO"});

    helix::MacroParamDefaultRecord record;
    record.values = {{"PURGE", "1"}};
    helix::MacroParamDefaults::instance().set("MY_MACRO", record);

    attach_widget(/*require_confirmation=*/true);
    widget.handle_clicked();
    helix::ui::UpdateQueue::instance().drain();

    CHECK_FALSE(widget_script_sent_containing(mock_client, "MY_MACRO"));
    lv_obj_t* prompt = lv_obj_find_by_name(lv_screen_active(), "macro_param_modal");
    REQUIRE(prompt != nullptr);
    lv_obj_t* field = lv_obj_find_by_name(prompt, "field_input");
    REQUIRE(field != nullptr);
    CHECK(std::string(lv_textarea_get_text(field)) == "PURGE=1");
    lv_obj_send_event(lv_obj_find_by_name(prompt, "btn_close"), LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    helix::MacroParamDefaults::instance().clear("MY_MACRO");
}

// Options tab: the "Default Parameters" entry and its editor

namespace {

/// The C++ config modal over the shipped XML, pointed at a widget whose config
/// lives in an ad-hoc panel. PanelWidgetManager creates per-panel config on
/// demand, so no panel needs to exist.
class ConfigModalDefaultsFixture : public XMLTestFixture {
  public:
    ConfigModalDefaultsFixture() {
        helix::MacroParamCache::instance().clear();
    }
    ~ConfigModalDefaultsFixture() override {
        ModalStack::instance().clear();
        helix::MacroParamCache::instance().clear();
    }

    /// populate_from_configfile() clears the cache on every call, so every
    /// macro the case needs goes in through ONE call.
    /// @p unknown names are registered with Klipper but absent from configfile.
    static void cache_macros(std::initializer_list<std::pair<const char*, const char*>> macros,
                             std::initializer_list<const char*> unknown = {}) {
        nlohmann::json cfg;
        std::vector<std::string> names(unknown.begin(), unknown.end());
        for (const auto& [name, gcode] : macros) {
            cfg[std::string("gcode_macro ") + name]["gcode"] = gcode;
            names.emplace_back(name);
        }
        std::unordered_set<std::string> known(names.begin(), names.end());
        helix::MacroParamCache::instance().populate_from_configfile(cfg, known);
    }

    helix::FavoriteMacroConfigModal& show_config_for(const char* macro, const char* icon = "") {
        // Seed the layout Config the modal actually reads: PanelWidgetConfig
        // drops config for widget ids absent from a loaded page, so a bare
        // set_widget_config() is a silent no-op. "favorite_macro:1" is a
        // registry id (multi-instance), so parse_widget_array keeps the entry.
        nlohmann::json widget = {
            {"id", "favorite_macro:1"},
            {"enabled", true},
            {"config",
             {{"macro", macro}, {"icon", icon}, {"color", 0}, {"require_confirmation", true}}}};
        nlohmann::json layout;
        layout["pages"].push_back({{"id", "main"}, {"widgets", nlohmann::json::array({widget})}});
        auto* cfg = helix::Config::get_instance();
        cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/defaults_test_panel", layout);

        auto& wc = helix::PanelWidgetManager::instance().get_widget_config("defaults_test_panel");
        wc.mark_dirty();
        wc.load();
        REQUIRE(wc.get_widget_config("favorite_macro:1").value("macro", "") == macro);

        modal_ = std::make_unique<helix::FavoriteMacroConfigModal>("favorite_macro:1",
                                                                   "defaults_test_panel");
        modal_->show(lv_screen_active());
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(modal_->dialog() != nullptr);
        return *modal_;
    }

    std::unique_ptr<helix::FavoriteMacroConfigModal> modal_;
};

} // namespace

TEST_CASE_METHOD(ConfigModalDefaultsFixture,
                 "Options shows Default Parameters only for macros that take parameters",
                 "[macro][favorite_config][defaults]") {
    cache_macros({{"MY_MACRO", "G1 E{params.TEMP|default(10)}"}, {"PLAIN_MACRO", "G28"}},
                 {"PY_LOAD"});

    // The visibility bind lives on the wrapper (a hidden flex child drops out of
    // layout); the row itself never carries the flag.
    auto& with_params = show_config_for("MY_MACRO");
    lv_obj_t* wrap = lv_obj_find_by_name(with_params.dialog(), "default_params_wrap");
    REQUIRE(wrap != nullptr);
    REQUIRE(lv_obj_find_by_name(with_params.dialog(), "row_default_params") != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(wrap));

    with_params.hide();
    helix::ui::UpdateQueue::instance().drain();

    auto& without_params = show_config_for("PLAIN_MACRO");
    lv_obj_t* plain_wrap = lv_obj_find_by_name(without_params.dialog(), "default_params_wrap");
    REQUIRE(plain_wrap != nullptr);
    CHECK(lv_obj_is_hidden(plain_wrap));

    without_params.hide();
    helix::ui::UpdateQueue::instance().drain();

    auto& unknown_params = show_config_for("PY_LOAD");
    lv_obj_t* unknown_wrap = lv_obj_find_by_name(unknown_params.dialog(), "default_params_wrap");
    REQUIRE(unknown_wrap != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(unknown_wrap));
}

TEST_CASE_METHOD(ConfigModalDefaultsFixture,
                 "Default Parameters opens the editor and Save persists the record",
                 "[macro][favorite_config][defaults]") {
    struct Row {
        const char* macro;
        bool known;
        const char* stored; ///< TEMP already saved, "" for no record
        const char* typed;
        std::map<std::string, std::string> expected;
    };
    const auto row = GENERATE(values<Row>({
        {"MY_MACRO", true, "200", "215", {{"TEMP", "215"}}},
        // Absent from configfile, so the editor takes free-form text.
        {"PY_LOAD", false, "", "purge=1", {{"PURGE", "1"}}},
    }));
    INFO(row.macro);
    if (row.known)
        cache_macros({{row.macro, "G1 E{params.TEMP|default(10)}"}});
    else
        cache_macros({}, {row.macro});
    if (*row.stored) {
        helix::MacroParamDefaultRecord existing;
        existing.values = {{"TEMP", row.stored}};
        helix::MacroParamDefaults::instance().set(row.macro, existing);
    }

    show_config_for(row.macro);
    lv_obj_send_event(lv_obj_find_by_name(modal_->dialog(), "row_default_params"), LV_EVENT_CLICKED,
                      nullptr);
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* editor = lv_obj_find_by_name(lv_screen_active(), "macro_param_modal");
    REQUIRE(editor != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(editor, "modal_title_save")));
    lv_obj_t* field = lv_obj_find_by_name(editor, "field_input");
    REQUIRE(field != nullptr);
    if (*row.stored)
        REQUIRE(std::string(lv_textarea_get_text(field)) == row.stored);
    lv_textarea_set_text(field, row.typed);

    // Turning the ask toggle off saves it off; left alone it stays on.
    if (row.known) {
        lv_obj_t* ask = lv_obj_find_by_name(lv_obj_find_by_name(editor, "ask_row"), "toggle");
        REQUIRE(lv_obj_has_state(ask, LV_STATE_CHECKED));
        lv_obj_remove_state(ask, LV_STATE_CHECKED);
        lv_obj_send_event(ask, LV_EVENT_VALUE_CHANGED, nullptr);
    }

    lv_obj_send_event(
        lv_obj_find_by_name(lv_obj_find_by_name(editor, "save_button_row"), "btn_primary"),
        LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();

    const helix::MacroParamDefaultRecord saved =
        helix::MacroParamDefaults::instance().get(row.macro);
    CHECK(saved.values == row.expected);
    CHECK(saved.ask_for_params == !row.known);
    helix::MacroParamDefaults::instance().clear(row.macro);
}

TEST_CASE_METHOD(ConfigModalDefaultsFixture,
                 "Appearance colors are swatches; a tap selects and saves one",
                 "[macro][favorite_config][swatch]") {
    auto& modal = show_config_for("PLAIN_MACRO");
    lv_obj_t* dlg = modal.dialog();

    lv_obj_t* red = lv_obj_find_by_name(dlg, "tile_color_swatch_0");
    lv_obj_t* theme_default = lv_obj_find_by_name(dlg, "tile_color_swatch_15");
    REQUIRE(red != nullptr);
    REQUIRE(theme_default != nullptr);
    CHECK(lv_obj_find_by_name(dlg, "tile_color_swatch_16") == nullptr);
    // The saved color 0 is the theme default, the last swatch.
    lv_subject_t* selected = lv_xml_get_subject(nullptr, "tile_color_selected");
    REQUIRE(selected != nullptr);
    CHECK(lv_subject_get_int(selected) == 15);

    lv_obj_t* amber = lv_obj_find_by_name(dlg, "tile_color_swatch_3");
    REQUIRE(amber != nullptr);
    lv_obj_send_event(amber, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(selected) == 3);
    auto& wc = helix::PanelWidgetManager::instance().get_widget_config("defaults_test_panel");
    CHECK(wc.get_widget_config("favorite_macro:1").value("color", 0u) == 0xFFC107u);
}

TEST_CASE_METHOD(ConfigModalDefaultsFixture,
                 "the config modal opens and binds after a printer switch",
                 "[macro][favorite_config][subjects]") {
    // Its subjects are registered once, with the widget factories, and nothing on a
    // printer switch's rebuild path registers them again.
    helix::register_favorite_macro_config_subjects();
    cache_macros({{"PLAIN_MACRO", "G28"}});
    REQUIRE(StaticSubjectRegistry::instance().deinit_one(
        "FavoriteMacroConfigSubjects", StaticSubjectRegistry::Scope::PrinterSwitch));
    REQUIRE(StaticSubjectRegistry::instance().deinit_one(
        "TileColorSubjects", StaticSubjectRegistry::Scope::PrinterSwitch));

    REQUIRE(lv_xml_get_subject(nullptr, "tile_color_swatch_color_0") != nullptr);
    lv_subject_t* tab = lv_xml_get_subject(nullptr, "fav_macro_config_tab");
    REQUIRE(tab != nullptr);

    auto& modal = show_config_for("PLAIN_MACRO");
    lv_obj_t* sec_macro = lv_obj_find_by_name(modal.dialog(), "section_macro");
    lv_obj_t* sec_options = lv_obj_find_by_name(modal.dialog(), "section_options");
    REQUIRE(sec_macro != nullptr);
    REQUIRE(sec_options != nullptr);

    lv_subject_set_int(tab, 2);
    lv_obj_update_layout(modal.dialog());
    CHECK(lv_obj_is_hidden(sec_macro));
    CHECK_FALSE(lv_obj_is_hidden(sec_options));
}

TEST_CASE_METHOD(ConfigModalDefaultsFixture, "a tap on a macro row selects and saves that macro",
                 "[macro][favorite_config]") {
    cache_macros({{"PLAIN_MACRO", "G28"}, {"OTHER_MACRO", "G1 X10"}});
    helix::writable_hardware(api()).parse_objects(
        nlohmann::json{"gcode_macro PLAIN_MACRO", "gcode_macro OTHER_MACRO"});
    struct ApiScope {
        IMoonrakerAPI* previous = get_moonraker_api();
        ~ApiScope() {
            set_moonraker_api(previous);
        }
    } api_scope;
    set_moonraker_api(&api());
    auto& modal = show_config_for("PLAIN_MACRO");
    lv_obj_t* list = lv_obj_find_by_name(modal.dialog(), "macro_list");
    REQUIRE(list != nullptr);

    const std::string other_label =
        helix::get_display_name("OTHER_MACRO", helix::DeviceType::MACRO);
    lv_obj_t* other = nullptr;
    for (uint32_t i = 0; i < lv_obj_get_child_count(list); ++i) {
        lv_obj_t* row = lv_obj_get_child(list, i);
        lv_obj_t* label = lv_obj_find_by_name(row, "option_label");
        if (label && other_label == lv_label_get_text(label))
            other = row;
    }
    REQUIRE(other != nullptr);
    CHECK(lv_obj_get_style_bg_opa(other, LV_PART_MAIN) == LV_OPA_TRANSP);
    lv_obj_send_event(other, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    // The picked row lights while the modal stays open.
    CHECK(lv_obj_get_style_bg_opa(other, LV_PART_MAIN) > LV_OPA_TRANSP);

    auto& wc = helix::PanelWidgetManager::instance().get_widget_config("defaults_test_panel");
    CHECK(wc.get_widget_config("favorite_macro:1").value("macro", "") == "OTHER_MACRO");
}

#if HELIX_HAS_IMAGE_ICONS
TEST_CASE_METHOD(ConfigModalDefaultsFixture, "a color icon turns the Appearance Color choice off",
                 "[macro][favorite_config][user_icons]") {
    helix::test::ScopedTempDir dir("macro_color_icon");
    const std::string icons = dir.file("icons");
    std::filesystem::create_directories(icons);
    REQUIRE(helix::test::write_color_png(icons + "/logo.png", 32, 32));
    REQUIRE(helix::test::write_square_png(icons + "/ink.png", 32, 32, true));
    helix::ui::user_icons::init(icons, dir.file("cache"));
    struct Unhook {
        ~Unhook() {
            helix::ui::user_icons::shutdown();
        }
    } unhook;
    cache_macros({{"PLAIN_MACRO", "G28"}});

    auto& modal = show_config_for("PLAIN_MACRO", "custom:logo");
    lv_obj_t* swatch = lv_obj_find_by_name(modal.dialog(), "tile_color_swatch_3");
    lv_obj_t* hint = lv_obj_find_by_name(modal.dialog(), "tile_color_icon_colors_hint");
    lv_obj_t* grid = lv_obj_find_by_name(modal.dialog(), "icon_grid");
    REQUIRE(swatch != nullptr);
    REQUIRE(hint != nullptr);
    REQUIRE(grid != nullptr);
    const auto color_off = [&] {
        const bool off = lv_obj_has_state(swatch, LV_STATE_DISABLED);
        CHECK(off == !lv_obj_is_hidden(hint));
        return off;
    };

    // Opened on the color icon: off, and the line says why.
    CHECK(color_off());
    // The user's icons close the grid in name order: ink (mono), then logo (color).
    const uint32_t n = lv_obj_get_child_count(grid);
    lv_obj_send_event(lv_obj_get_child(grid, 0), LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(color_off());
    lv_obj_send_event(lv_obj_get_child(grid, n - 1), LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(color_off());
    lv_obj_send_event(lv_obj_get_child(grid, n - 2), LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(color_off());

    // A card opened on the default icon has the choice on, whatever the last card had.
    lv_obj_send_event(lv_obj_get_child(grid, n - 1), LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(color_off());
    modal.hide();
    helix::ui::UpdateQueue::instance().drain();
    auto& plain = show_config_for("PLAIN_MACRO");
    lv_obj_t* plain_swatch = lv_obj_find_by_name(plain.dialog(), "tile_color_swatch_3");
    REQUIRE(plain_swatch != nullptr);
    CHECK_FALSE(lv_obj_has_state(plain_swatch, LV_STATE_DISABLED));
}
#endif

TEST_CASE("favorite macro config round-trips all fields", "[macro][favorite_config]") {
    FavoriteMacroConfig c;
    c.macro = "BED_MESH_CALIBRATE";
    c.icon = "wrench";
    c.color = 0x7B1FA2;
    c.require_confirmation = false;

    auto j = favorite_macro_config_to_json(c);
    auto back = favorite_macro_config_from_json(j);

    REQUIRE(back.macro == "BED_MESH_CALIBRATE");
    REQUIRE(back.icon == "wrench");
    REQUIRE(back.color == 0x7B1FA2u);
    REQUIRE(back.require_confirmation == false);
}

TEST_CASE("favorite macro config writes only what differs, in the new spelling",
          "[macro][favorite_config]") {
    FavoriteMacroConfig plain;
    plain.macro = "G28";
    const auto j = favorite_macro_config_to_json(plain);
    CHECK(j.contains("macro"));
    CHECK_FALSE(j.contains("icon"));
    CHECK_FALSE(j.contains("color"));
    CHECK_FALSE(j.contains("require_confirmation"));

    const auto converted = favorite_macro_config_to_json(favorite_macro_config_from_json(
        nlohmann::json{{"macro", "PURGE"}, {"skip_param_prompt", true}}));
    CHECK_FALSE(converted.contains("skip_param_prompt"));
    REQUIRE(converted.contains("require_confirmation"));
    CHECK(converted["require_confirmation"] == false);
}
