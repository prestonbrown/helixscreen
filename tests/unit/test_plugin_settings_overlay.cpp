// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "ui_nav_manager.h"
#include "ui_presentation_gate.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/plugin_host_test_support.h"
#include "../test_helpers/plugin_test_support.h"
#include "config.h"
#include "display_settings_manager.h"
#include "lua_runtime.h"
#include "plugin_settings_overlay.h"

#include <filesystem>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using namespace helix::plugin::test;

namespace {

/// LVGLUITestFixture plus a deterministic navigation seed: animations off so the
/// go_back close path runs inline, and panel_stack_[0] holding a stand-in base panel.
class SettingsFx : public LVGLUITestFixture {
  public:
    std::array<lv_obj_t*, kUiPanelCount> panels{};

    SettingsFx() {
        DisplaySettingsManager::instance().set_animations_enabled(false);
        for (auto& p : panels)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels.data());
    }
    ~SettingsFx() override {
        drain();
        process_lvgl(100); // deferred overlay deletes
        DisplaySettingsManager::instance().set_animations_enabled(true);
    }
};

/// Reads a Lua global back as an integer.
long long int_global(LuaRuntime* rt, const char* name) {
    lua_getglobal(rt->state(), name);
    long long v = lua_tointeger(rt->state(), -1);
    lua_pop(rt->state(), 1);
    return v;
}

/// Loads widget-demo, runs @p script in it, and opens its generated settings screen.
PluginSettingsOverlay* open_widget_demo(HostRig& rig, const char* script = "") {
    rig.host->load_from("tests/fixtures/plugins");
    LuaRuntime* rt = rig.host->runtime("widget-demo");
    REQUIRE(rt);
    REQUIRE(rt->run_string(script, "t"));
    REQUIRE(rig.host->open_settings("widget-demo"));
    drain();
    PluginSettingsOverlay* screen = rig.host->settings_screen("widget-demo");
    REQUIRE(screen);
    return screen;
}

/// The widget named @p name inside the row of setting @p key.
lv_obj_t* in_row(PluginSettingsOverlay* screen, const char* key, const char* name) {
    lv_obj_t* row = screen->row_for(key);
    REQUIRE(row);
    lv_obj_t* obj = lv_obj_find_by_name(row, name);
    REQUIRE(obj);
    return obj;
}

} // namespace

TEST_CASE_METHOD(SettingsFx, "slider rows show the formatted value and write it on release",
                 "[plugin][plugin_settings]") {
    HostRig rig(enabled("widget-demo", {}));
    PluginSettingsOverlay* screen = open_widget_demo(rig, R"(seen = nil
        helix.settings.on_change("step", function(v) seen = v end))");

    // A Float row's slider carries the value x100; its label must not.
    CHECK(std::string(lv_label_get_text(in_row(screen, "ratio", "value_label"))) == "0.5");

    // An Int row's label follows the drag live, and the write lands on release.
    lv_obj_t* slider = in_row(screen, "step", "slider");
    lv_obj_t* label = in_row(screen, "step", "value_label");
    CHECK(std::string(lv_label_get_text(label)) == "5");
    lv_slider_set_value(slider, 7, LV_ANIM_OFF);
    lv_obj_send_event(slider, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK(std::string(lv_label_get_text(label)) == "7");
    CHECK_FALSE(rig.block["settings"].contains("widget-demo")); // no write before release
    lv_obj_send_event(slider, LV_EVENT_RELEASED, nullptr);
    drain();
    CHECK(std::string(lv_label_get_text(label)) == "7");
    process_lvgl(600); // the settings write waits for its timer
    CHECK(rig.block["settings"]["widget-demo"]["step"] == json(7));
    CHECK(int_global(rig.host->runtime("widget-demo"), "seen") == 7);
}

TEST_CASE_METHOD(SettingsFx, "an open screen follows the value the plugin settles on",
                 "[plugin][plugin_settings]") {
    HostRig rig(enabled("widget-demo", {}));
    PluginSettingsOverlay* screen =
        open_widget_demo(rig, R"(helix.settings.on_change("step", function(v)
            if v > 10 then helix.settings.set("step", 10) end
        end))");
    lv_obj_t* slider = in_row(screen, "step", "slider");
    REQUIRE(lv_slider_get_value(slider) == 5);
    REQUIRE(rig.host->runtime("widget-demo")->run_string(R"(helix.settings.set("step", 8))", "t"));
    CHECK(lv_slider_get_value(slider) == 8);

    lv_slider_set_value(slider, 15, LV_ANIM_OFF);
    // The clamp is the stored state, so releasing at 10 again is not a write.
    for (int i = 0; i < 2; ++i) {
        lv_obj_send_event(slider, LV_EVENT_RELEASED, nullptr);
        drain();
        CHECK(lv_slider_get_value(slider) == 10);
    }
}

TEST_CASE_METHOD(SettingsFx, "a text row writes once per value and refuses one out of range",
                 "[plugin][plugin_settings]") {
    HostRig rig(enabled("widget-demo", {}));
    PluginSettingsOverlay* screen = open_widget_demo(rig, R"(count = 0
        helix.settings.on_change("name", function(v) count = count + 1 end))");
    lv_obj_t* input = in_row(screen, "name", "value_input");
    CHECK(std::string(lv_textarea_get_text(input)) == "x"); // default value shown

    // The keyboard confirm path reports ready and then defocused.
    lv_textarea_set_text(input, "y");
    lv_obj_send_event(input, LV_EVENT_READY, nullptr);
    lv_obj_send_event(input, LV_EVENT_DEFOCUSED, nullptr);
    drain();
    process_lvgl(600); // the settings write waits for its timer
    CHECK(rig.block["settings"]["widget-demo"]["name"] == json("y"));

    // kMaxSettingString is 1024; 1100 characters do not fit the declaration.
    lv_textarea_set_text(input, std::string(1100, 'z').c_str());
    lv_obj_send_event(input, LV_EVENT_READY, nullptr);
    drain();
    CHECK(std::string(lv_textarea_get_text(input)) == "y");
    process_lvgl(600);
    CHECK(rig.block["settings"]["widget-demo"]["name"] == json("y"));
    CHECK(int_global(rig.host->runtime("widget-demo"), "count") == 1);
}

TEST_CASE_METHOD(SettingsFx, "an action row runs the manifest's callback through the event path",
                 "[plugin][plugin_settings]") {
    HostRig rig(enabled("widget-demo", {}));
    PluginSettingsOverlay* screen = open_widget_demo(rig);
    lv_obj_t* row = screen->row_for("ping");
    REQUIRE(row);
    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    drain();
    // The handler set the plugin's status subject to "pinged"; the info row is
    // bound to it, so the binding is the observable.
    CHECK(std::string(lv_label_get_text(in_row(screen, "state", "value"))) == "pinged");
}

TEST_CASE_METHOD(SettingsFx, "toggle and dropdown rows write through the event path",
                 "[plugin][plugin_settings]") {
    HostRig rig(enabled("widget-demo", {}));
    PluginSettingsOverlay* screen = open_widget_demo(rig);

    lv_obj_t* toggle = in_row(screen, "enabled", "toggle");
    lv_obj_remove_state(toggle, LV_STATE_CHECKED);
    lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
    drain();
    process_lvgl(600); // the settings write waits for its timer
    CHECK(rig.block["settings"]["widget-demo"]["enabled"] == json(false));

    lv_obj_t* dropdown = in_row(screen, "mode", "dropdown");
    CHECK(std::string(lv_dropdown_get_options(dropdown)) == "a\nb");
    lv_dropdown_set_selected(dropdown, 1); // "b"
    lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
    drain();
    process_lvgl(600);
    CHECK(rig.block["settings"]["widget-demo"]["mode"] == json("b"));
}

TEST_CASE_METHOD(SettingsFx, "a reloaded plugin ignores its old screen's rows",
                 "[plugin][plugin_settings]") {
    HostRig rig(enabled("widget-demo", {}));
    PluginSettingsOverlay* old = open_widget_demo(rig);

    // Unload queues the close but the old screen is still up when the plugin
    // comes back under the same id; its rows must not reach the new instance.
    rig.host->disable("widget-demo");
    REQUIRE(rig.host->enable("widget-demo"));
    lv_obj_t* slider = in_row(old, "step", "slider");
    lv_slider_set_value(slider, 19, LV_ANIM_OFF);
    lv_obj_send_event(slider, LV_EVENT_RELEASED, nullptr);

    CHECK_FALSE(rig.block["settings"].contains("widget-demo"));
    drain();
    process_lvgl(500);
    CHECK(rig.host->settings_screen("widget-demo") == nullptr);
}

TEST_CASE_METHOD(SettingsFx, "unloading a plugin closes its open settings screen",
                 "[plugin][plugin_settings]") {
    HostRig rig(enabled("widget-demo", {}));
    open_widget_demo(rig);
    REQUIRE(NavigationManager::instance().has_open_overlays());

    rig.host->disable("widget-demo");
    drain(); // close_overlay queues go_back; its body runs on the next queue pass
    process_lvgl(500);
    CHECK_FALSE(NavigationManager::instance().has_open_overlays());
    CHECK(rig.host->settings_screen("widget-demo") == nullptr);
    CHECK(lv_obj_find_by_name(lv_screen_active(), "settings_rows") == nullptr);
}

TEST_CASE_METHOD(SettingsFx, "a navbar tap during the close slide-out still tears the screen down",
                 "[plugin][plugin_settings]") {
    DisplaySettingsManager::instance().set_animations_enabled(true);
    HostRig rig(enabled("widget-demo", {}));
    open_widget_demo(rig);
    process_lvgl(500); // slide-in complete
    auto& nav = NavigationManager::instance();
    nav.go_back();
    drain(); // popped; the close callback waits for the slide-out
    NavigationManagerTestAccess::switch_to_panel(nav, helix::PanelId::Controls);
    drain();
    process_lvgl(500);
    drain();
    process_lvgl(100);

    // The host still lives, so only navigation can have torn the screen down.
    CHECK(rig.host->settings_screen("widget-demo") == nullptr);
    CHECK(lv_obj_find_by_name(lv_screen_active(), "settings_rows") == nullptr);
}

TEST_CASE_METHOD(SettingsFx, "a settings_overlay component replaces the screen and opens once",
                 "[plugin][plugin_settings]") {
    HostRig rig(enabled_all({{"subscribe-demo", {}}, {"custom-settings", {}}}));
    rig.host->load_from("tests/fixtures/plugins");
    LuaRuntime* rt = rig.host->runtime("subscribe-demo");
    REQUIRE(rt);
    // Both requests present before the first queued push lands.
    REQUIRE(rt->run_string(R"(helix.ui.open_settings("custom-settings")
        helix.ui.open_settings("custom-settings"))",
                           "t"));
    drain();
    CHECK(NavigationManager::instance().has_open_overlays());
    CHECK(rig.host->overlays().open_count("custom-settings") == 1);
    CHECK(rig.host->settings_screen("custom-settings") == nullptr);
    CHECK(lv_obj_find_by_name(lv_screen_active(), "custom-settings__marker"));
}

TEST_CASE_METHOD(SettingsFx,
                 "a loaded plugin's settings survive a rescan that shifts the plugin list",
                 "[plugin][plugin_settings][2103]") {
    namespace fs = std::filesystem;
    TempDir tmp;
    for (const char* name : {"hello", "looper", "widget-demo"})
        fs::copy(fs::path("tests/fixtures/plugins") / name, tmp.path / name,
                 fs::copy_options::recursive);
    HostRig rig(enabled_all({{"hello", {"gcode"}}, {"looper", {}}, {"widget-demo", {}}}));
    rig.host->load_from(tmp.path.string());
    REQUIRE(rig.host->runtime("widget-demo"));

    // A plugin that sorts first moves every row after it one slot along.
    fs::copy(fs::path("tests/fixtures/plugins") / "custom-settings", tmp.path / "custom-settings",
             fs::copy_options::recursive);
    rig.host->rescan({"custom-settings"});
    drain();
    REQUIRE(rig.host->plugins().front().dir_name == "custom-settings");

    REQUIRE(rig.host->open_settings("widget-demo"));
    drain();
    PluginSettingsOverlay* screen = rig.host->settings_screen("widget-demo");
    REQUIRE(screen);
    CHECK(screen->row_for("step") != nullptr);
}

TEST_CASE_METHOD(SettingsFx, "helix.ui.open_settings opens another plugin's settings once",
                 "[plugin][plugin_settings]") {
    HostRig rig(enabled_all({{"subscribe-demo", {}}, {"widget-demo", {}}}));
    rig.host->load_from("tests/fixtures/plugins");
    LuaRuntime* rt = rig.host->runtime("subscribe-demo");
    REQUIRE(rt);
    auto& nav = NavigationManager::instance();
    const size_t stack_before = NavigationManagerTestAccess::panel_stack(nav).size();
    REQUIRE(rt->run_string(R"(first = helix.ui.open_settings("widget-demo")
        again = helix.ui.open_settings("widget-demo")
        none = helix.ui.open_settings("subscribe-demo")
        unknown = helix.ui.open_settings("not-loaded"))",
                           "t"));
    drain();
    auto bool_global = [rt](const char* name) {
        lua_getglobal(rt->state(), name);
        bool v = lua_toboolean(rt->state(), -1);
        lua_pop(rt->state(), 1);
        return v;
    };
    CHECK(bool_global("first"));
    CHECK(bool_global("again"));
    CHECK_FALSE(bool_global("none"));    // no settings and no settings_overlay
    CHECK_FALSE(bool_global("unknown")); // not loaded
    CHECK_FALSE(rig.host->set_setting("not-loaded", "k", json(1)));
    PluginSettingsOverlay* screen = rig.host->settings_screen("widget-demo");
    REQUIRE(screen);
    CHECK(screen->row_for("step") != nullptr);
    CHECK(NavigationManagerTestAccess::panel_stack(nav).size() == stack_before + 1);
}

TEST_CASE_METHOD(SettingsFx, "helix.ui.open_settings opens nothing when the target unloads first",
                 "[plugin][plugin_settings]") {
    HostRig rig(enabled_all({{"subscribe-demo", {}}, {"widget-demo", {}}}));
    rig.host->load_from("tests/fixtures/plugins");
    LuaRuntime* rt = rig.host->runtime("subscribe-demo");
    REQUIRE(rt);
    bool blocked = true;
    rig.host->presenter().set_wake([] {});
    rig.host->presenter().set_covers_source([&blocked] {
        helix::ui::AppCovers c;
        c.app_modal = blocked;
        return c;
    });
    REQUIRE(rt->run_string(R"(queued = helix.ui.open_settings("widget-demo"))", "t"));
    drain();
    REQUIRE(rig.host->settings_screen("widget-demo") == nullptr); // held behind the app cover

    rig.host->disable("widget-demo");
    blocked = false;
    rig.host->presenter().pump();
    drain();
    CHECK(rig.host->settings_screen("widget-demo") == nullptr);
    CHECK_FALSE(NavigationManager::instance().has_open_overlays());
}

#endif // HELIX_HAS_PLUGINS
