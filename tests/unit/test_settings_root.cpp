// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_nav_manager.h"
#include "ui_panel_settings.h"
#include "ui_printer_manager_overlay.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/application_test_access.h"
#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/plugin_host_test_support.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/widget_in_tree.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "app_globals.h"
#include "config.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "ethernet_backend_mock.h"
#include "ethernet_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "platform_info.h"
#include "plugins_overlay.h"
#include "printer_hardware_validation_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "settings_root_status.h"
#include "system_settings_manager.h"
#include "theme_manager.h"
#include "wifi_backend_mock.h"
#include "wifi_manager.h"

#include <array>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {
struct RootFixture : LVGLUITestFixture {
    // Declared first so it is torn down LAST: the WiFiManager and the mocks below
    // go while the runtime config still says test mode. Without it a manager built
    // in these cases picks a real platform backend, and WifiBackend::create()'s
    // start_async() hands it a worker thread with no join site here
    // (prestonbrown/helixscreen#1531).
    ScopedRuntimeConfig scoped_config_;
    // The root reads each link through what the fixture hands it: a
    // WiFiManager around a mock the fixture holds, and an EthernetManager its
    // factory builds around another. Both are fresh for every case, so none
    // sees the link state another left.
    std::shared_ptr<EthernetBackendMock> ethernet_mock_;
    SettingsPanel::EthernetManagerFactory saved_ethernet_factory_;
    WifiBackendMock* wifi_mock_ = nullptr;
    std::shared_ptr<helix::WiFiManager> wifi_manager_;
    lv_obj_t* root_ = nullptr;
    RootFixture() {
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;
        get_runtime_config()->use_real_ethernet = false;

        ethernet_mock_ = std::make_shared<EthernetBackendMock>();
        saved_ethernet_factory_ = get_global_settings_panel().set_ethernet_manager_factory(
            [mock = ethernet_mock_] { return std::make_unique<EthernetManager>(mock); });
        auto wifi_backend = std::make_unique<WifiBackendMock>();
        wifi_backend->set_silent(true);
        wifi_mock_ = wifi_backend.get();
        wifi_manager_ =
            std::make_shared<helix::WiFiManager>(std::move(wifi_backend), /*silent=*/true);
        wifi_manager_->init_self_reference(wifi_manager_);
        get_global_settings_panel().set_wifi_manager(wifi_manager_);

        // Nothing in this fixture runs PrinterCapabilitiesState::init_subjects(),
        // so printer_has_speaker is otherwise absent and the Sound row's gate
        // resolves to nothing.
        helix::test::xml_stand_in("printer_has_speaker", 1);
        SettingsManager::instance().init_subjects();
        get_global_settings_panel().init_subjects();
        root_ = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "settings_panel", nullptr));
        REQUIRE(root_ != nullptr);
        process_lvgl(5);
    }
    ~RootFixture() override {
        if (root_ && helix::test::widget_in_tree(root_))
            lv_obj_delete(root_);
        helix::ui::UpdateQueue::instance().drain();
        get_global_settings_panel().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();

        // The root goes back to the global WiFiManager and to building its own
        // EthernetManager; nothing of this case's stays with it.
        get_global_settings_panel().set_wifi_manager(nullptr);
        get_global_settings_panel().set_ethernet_manager_factory(
            std::move(saved_ethernet_factory_));
        // Never leaves an HttpExecutor worker parked in a held status read.
        wifi_mock_->release_held_status();
        wifi_manager_.reset();
    }
    lv_obj_t* find(const char* n) const {
        return lv_obj_find_by_name(root_, n);
    }
    void set_int(const char* subject, int v) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, subject);
        REQUIRE(s != nullptr);
        lv_subject_set_int(s, v);
        process_lvgl(5);
    }
};
} // namespace

TEST_CASE_METHOD(RootFixture,
                 "settings root: Sound and Updates hide when they have nothing to offer",
                 "[settings][settings_root]") {
    struct Row {
        const char* row;
        int speaker, show_update_settings, firmware_managed, unavailable;
        bool hidden;
    };
    static constexpr Row kRows[] = {
        {"row_sound", 0, 0, 0, 0, true},    {"row_sound", 1, 0, 0, 0, false},
        {"row_updates", 1, 0, 0, 0, true},  {"row_updates", 1, 0, 1, 0, false},
        {"row_updates", 1, 1, 0, 0, false}, {"row_updates", 1, 0, 0, 1, false},
    };
    for (const Row& r : kRows) {
        CAPTURE(r.row, r.speaker, r.show_update_settings, r.firmware_managed, r.unavailable);
        set_int("printer_has_speaker", r.speaker);
        set_int("show_update_settings", r.show_update_settings);
        set_int("updates_firmware_managed", r.firmware_managed);
        set_int("updates_unavailable", r.unavailable);
        CHECK(lv_obj_is_hidden(find(r.row)) == r.hidden);
    }
}

#if HELIX_HAS_PLUGINS
TEST_CASE_METHOD(RootFixture,
                 "settings root: Plugins shows once a plugin exists, never in safe mode",
                 "[settings][settings_root][crash_loop]") {
    REQUIRE(find("row_plugins") != nullptr);

    helix::ConfigDirGuard guard("plugins-row");
    // The host boots from the per-printer cache: HELIX_CACHE_DIR decides where
    // that is, and no driver is built (no Moonraker here).
    helix::plugin::test::TempDir cache_root;
    helix::ScopedEnv cache_dir("HELIX_CACHE_DIR", cache_root.path.string().c_str());
    helix::ScopedEnv no_plugin_dir("HELIX_PLUGIN_DIR", nullptr);
    helix::Config config;
    Application app;
    ApplicationTestAccess::neutralize_destructor(app);
    ApplicationTestAccess::set_config(app, &config);

    const std::filesystem::path plugins =
        cache_root.path / "plugins" /
        (config.get_active_printer_id().empty() ? "default" : config.get_active_printer_id());

    // A host over an empty cache exists, but no plugin does.
    std::filesystem::create_directories(plugins);
    ApplicationTestAccess::init_plugins(app);
    process_lvgl(5);
    CHECK(lv_obj_is_hidden(find("row_plugins")));

    std::filesystem::copy("tests/fixtures/plugins/hello", plugins / "hello",
                          std::filesystem::copy_options::recursive);
    for (bool safe_mode : {true, false}) {
        CAPTURE(safe_mode);
        get_runtime_config()->crash_loop_safe_mode = safe_mode;
        ApplicationTestAccess::init_plugins(app);
        process_lvgl(5);
        CHECK(lv_obj_is_hidden(find("row_plugins")) == safe_mode);
    }
}
#endif

namespace {
// What the row reads once the async probe reports Ethernet up (the presenter's own output).
std::string ethernet_status() {
    return helix::settings::status::connection(true, helix::ui::wifi::LinkPhase::Disconnected, "");
}

std::string status_text(lv_obj_t* root, const char* row) {
    lv_obj_t* r = lv_obj_find_by_name(root, row);
    REQUIRE(r != nullptr);
    lv_obj_t* s = lv_obj_find_by_name(r, "status");
    REQUIRE(s != nullptr);
    return lv_label_get_text(s);
}
} // namespace

TEST_CASE_METHOD(RootFixture, "settings root: status lines follow values on return",
                 "[settings][settings_root]") {
    // "onedark" (filename) and "One Dark" (name) are unambiguous.
    const helix::ThemeData saved_theme = theme_manager_get_active_theme();
    const bool saved_dark = theme_manager_is_dark_mode();
    helix::ThemeData onedark = helix::load_theme_from_file("onedark");
    REQUIRE(onedark.is_valid());
    REQUIRE(onedark.name == "One Dark");
    theme_manager_apply_theme(onedark, saved_dark);

    lv_subject_t* hw_level =
        get_printer_state().hardware_validation_state().get_hardware_status_level_subject();
    const int saved_hw_level = lv_subject_get_int(hw_level);
    std::vector<std::pair<lv_subject_t*, int>> saved;
    auto set_and_remember = [&](const char* name, int value) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        saved.emplace_back(subject, lv_subject_get_int(subject));
        set_int(name, value);
    };
    set_and_remember("settings_sounds_enabled", 1);
    set_and_remember("settings_volume", 40);
    set_and_remember("settings_brightness", 65);
    set_and_remember("settings_display_sleep", 600);
    set_and_remember("settings_has_dimming", 1);
    set_and_remember("settings_dark_mode", 1);
    set_and_remember("settings_time_format", 1);
    set_and_remember("updates_firmware_managed", 1);
    lv_subject_set_int(hw_level, 1);
    get_global_settings_panel().on_activate();
    process_lvgl(5);

    namespace status = helix::settings::status;
    const std::string language = SystemSettingsManager::instance().get_language_display_name();
    CHECK_FALSE(language.empty());
    CHECK(status_text(root_, "row_sound") == status::sound(true, 40));
    CHECK(status_text(root_, "row_display") == status::display(65, 600, true));
    CHECK(status_text(root_, "row_appearance") == status::appearance(true, "One Dark"));
    CHECK(status_text(root_, "row_devices") == status::devices(1));
    CHECK(status_text(root_, "row_updates") == status::updates(0, "", "", true));
    CHECK(status_text(root_, "row_language_time") == status::language_time(language, 1));

    set_int("settings_volume", 0);
    CHECK(status_text(root_, "row_sound") == status::sound(true, 40)); // no observer
    get_global_settings_panel().on_activate();
    process_lvgl(5);
    CHECK(status_text(root_, "row_sound") == status::sound(true, 0));

    lv_subject_set_int(hw_level, saved_hw_level);
    for (const auto& [subject, value] : saved) {
        lv_subject_set_int(subject, value);
    }
    theme_manager_apply_theme(saved_theme, saved_dark);
    get_global_settings_panel().refresh_status_lines();
    process_lvgl(5);
}

TEST_CASE_METHOD(RootFixture,
                 "settings root: a later refresh's provisional status remembers Ethernet",
                 "[settings][settings_root]") {
    // First refresh resolves via the async probe, latching last_ethernet_up_.
    get_global_settings_panel().refresh_status_lines();
    REQUIRE(
        wait_until([&]() { return status_text(root_, "row_connection") == ethernet_status(); }));

    // A second refresh's synchronous, pre-probe write must already read the
    // remembered state rather than guessing until its own probe lands.
    get_global_settings_panel().refresh_status_lines();
    CHECK(status_text(root_, "row_connection") == ethernet_status());
}

TEST_CASE_METHOD(RootFixture, "settings root: tapping a row opens its overlay",
                 "[settings][settings_root]") {
    DisplaySettingsManager::instance().set_animations_enabled(false);
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels)
        p = lv_obj_create(lv_screen_active());
    NavigationManager::instance().set_panels(panels.data());
    struct Row {
        const char* row;
        const char* overlay; // the XML component name the stack records
    };
    static constexpr Row kRows[] = {
        {"row_printer", "printer_manager_overlay"},
#if HELIX_HAS_PLUGINS
        {"row_plugins", "plugins_overlay"},
#endif
    };
    {
#if HELIX_HAS_PLUGINS
        helix::plugin::test::HostRig rig; // the host whose plugins get listed
#endif
        // The click hands the overlay the panel's parent_screen_; the fixture
        // builds the XML directly, so seed it the way DisplayManager does.
        get_global_settings_panel().setup(root_, test_screen());
        for (const Row& r : kRows) {
            CAPTURE(r.row);
            lv_obj_t* row = find(r.row);
            REQUIRE(row);
            lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
            REQUIRE(NavigationManager::instance().overlay_stack_names().size() == 1);
            CHECK(NavigationManager::instance().overlay_stack_names()[0] == r.overlay);

            NavigationManager::instance().go_back();
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(100);
            CHECK(NavigationManager::instance().overlay_stack_names().empty());
        }
    } // the rig dies after the overlay it fed is closed
    destroy_printer_manager_overlay();
#if HELIX_HAS_PLUGINS
    helix::plugin::PluginsOverlay& ov = helix::plugin::get_plugins_overlay();
    if (lv_obj_t* r = ov.root()) {
        lv_obj_t* held = r;
        ov.destroy_overlay_ui(held);
    }
#endif
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(100); // deferred deletes
    DisplaySettingsManager::instance().set_animations_enabled(true);
}

namespace {

/// Settles a first refresh, then takes Ethernet down, so the row reports the
/// Wi-Fi state from the next refresh on.
void settle_with_ethernet_down(RootFixture& f) {
    f.wifi_mock_->clear_status_callers();
    get_global_settings_panel().refresh_status_lines();
    REQUIRE(f.wait_until([&]() {
        return status_text(f.root_, "row_connection") == "Ethernet" &&
               !f.wifi_mock_->status_callers().empty();
    }));
    f.ethernet_mock_->set_connected_state(false);
}

} // namespace

TEST_CASE_METHOD(RootFixture, "settings root: the Wi-Fi status is read off the UI thread",
                 "[settings][settings_root]") {
    // On wpa_supplicant a status read is a control-socket round trip that can
    // wait 10s, so the panel's own thread must never make one.
    settle_with_ethernet_down(*this);
    wifi_mock_->set_connected_state(true, "TestSSID", "192.168.1.100", 75);
    wifi_mock_->clear_status_callers();

    get_global_settings_panel().refresh_status_lines();
    REQUIRE(wait_until([&]() { return status_text(root_, "row_connection") == "Wi-Fi TestSSID"; }));

    const auto callers = wifi_mock_->status_callers();
    REQUIRE_FALSE(callers.empty());
    for (const auto& id : callers) {
        CHECK(id != std::this_thread::get_id());
    }
}

TEST_CASE_METHOD(RootFixture, "settings root: a superseded refresh's Wi-Fi probe is dropped",
                 "[settings][settings_root]") {
    settle_with_ethernet_down(*this);

    // Every value the row takes, so a stale answer that is overwritten a
    // moment later still shows up.
    lv_subject_t* row = lv_xml_get_subject(nullptr, "settings_status_connection");
    REQUIRE(row != nullptr);
    std::vector<std::string> shown;
    lv_observer_t* recorder = lv_subject_add_observer(
        row,
        [](lv_observer_t* o, lv_subject_t* s) {
            static_cast<std::vector<std::string>*>(lv_observer_get_user_data(o))
                ->push_back(lv_subject_get_string(s));
        },
        &shown);

    // The first refresh's read answers "Stale", then parks until released.
    wifi_mock_->set_connected_state(true, "Stale", "192.168.1.100", 75);
    wifi_mock_->clear_status_callers();
    wifi_mock_->hold_next_status();
    get_global_settings_panel().refresh_status_lines();
    REQUIRE(wait_until([&]() { return !wifi_mock_->status_callers().empty(); }));

    wifi_mock_->set_connected_state(true, "Fresh", "192.168.1.100", 75);
    get_global_settings_panel().refresh_status_lines();
    wifi_mock_->release_held_status();
    REQUIRE(wait_until([&]() { return status_text(root_, "row_connection") == "Wi-Fi Fresh"; }));
    process_lvgl(50);

    lv_observer_delete(recorder);
    for (const auto& text : shown) {
        CHECK(text != "Wi-Fi Stale");
    }
}

TEST_CASE_METHOD(RootFixture, "settings root: Android shows the printer host as its connection",
                 "[settings][settings_root]") {
    // Neither backend exists on Android (wifi_backend.cpp, ethernet_backend.cpp
    // both compile to nullptr under __ANDROID__), so the row must show the
    // printer host instead of probing hardware this build has no access to.
    helix::Config* config = helix::Config::get_instance();
    const std::string host_key = config->df() + "moonraker_host";
    const std::string port_key = config->df() + "moonraker_port";
    const std::string saved_host = config->get<std::string>(host_key, "");
    const int saved_port = config->get<int>(port_key, 7125);
    config->set<std::string>(host_key, "192.168.1.42");
    config->set<int>(port_key, 7125);

    // The root builds its EthernetManager through the factory it is given.
    // Installing one drops any manager the root holds, so the count starts at
    // zero whatever an earlier case left. The root keeps the factory until
    // this fixture puts its own back, so it shares the count and the mock by
    // value and borrows nothing of this case.
    const auto built = std::make_shared<int>(0);
    get_global_settings_panel().set_ethernet_manager_factory([built, mock = ethernet_mock_] {
        ++*built;
        return std::make_unique<EthernetManager>(mock);
    });

    helix::set_platform_override(1); // force Android
    get_global_settings_panel().refresh_status_lines();
    helix::set_platform_override(-1);

    CHECK(status_text(root_, "row_connection") == "192.168.1.42:7125");

    // The platform has no backend for an EthernetManager: building one only logs an error.
    CHECK(*built == 0);

    config->set<std::string>(host_key, saved_host);
    config->set<int>(port_key, saved_port);
}
