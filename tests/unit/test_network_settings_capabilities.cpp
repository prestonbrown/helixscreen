// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_network_settings_capabilities.cpp
 * @brief The Forget control, the WiFi radio toggle and the country row are
 *        shown only when the backend can perform them
 *        (prestonbrown/helixscreen#1429).
 */

#include "ui_overlay_network_settings.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/lvgl_event_hook_probe.h"
#include "../test_helpers/network_settings_overlay_test_access.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/update_queue.h"
#include "lvgl.h"
#include "system_settings_manager.h"
#include "wifi_backend_mock.h"
#include "wifi_country.h"
#include "wifi_manager.h"

#include <spdlog/fmt/fmt.h>

#include <atomic>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using Access = NetworkSettingsOverlayTestAccess;

namespace {

/// A backend that owns neither the credential store nor the radio, the shape
/// of a printer whose network daemon manages WiFi.
class NoForgetNoToggleBackend : public WifiBackendMock {
  public:
    bool supports_forget() const override {
        return false;
    }
    bool supports_radio_toggle() const override {
        return false;
    }
    bool supports_country() const override {
        return false;
    }
};

/// A radio whose 5 GHz support is unknown until a scan proves it.
class LateFiveGhzBackend : public WifiBackendMock {
  public:
    explicit LateFiveGhzBackend(std::shared_ptr<std::atomic<bool>> five_ghz)
        : five_ghz_(std::move(five_ghz)) {}
    bool supports_5ghz() const override {
        return five_ghz_->load();
    }

  private:
    std::shared_ptr<std::atomic<bool>> five_ghz_;
};

class CapabilityFixture : public LVGLUITestFixture {
  protected:
    ScopedRuntimeConfig scoped_config;

    // A radio country these tests set is remembered; it would be sent to the
    // next test's world-domain mock radio.
    CapabilityFixture() {
        helix::SystemSettingsManager::instance().set_wifi_country_last_seen("");
    }
    ~CapabilityFixture() {
        helix::SystemSettingsManager::instance().set_wifi_country_last_seen("");
    }

    lv_obj_t* open_overlay(NetworkSettingsOverlay& overlay, std::unique_ptr<WifiBackend> backend) {
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;
        auto wm = std::make_shared<helix::WiFiManager>(std::move(backend));
        wm->init_self_reference(wm);
        // The process-wide overlay may have its subjects up from an earlier case.
        overlay.ensure_subjects();
        overlay.register_callbacks();
        Access::wifi_manager(overlay) = wm;
        lv_obj_t* root = overlay.create(test_screen());
        REQUIRE(root != nullptr);
        overlay.on_activate();
        return root;
    }

    static bool hidden(lv_obj_t* root, const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(root, name);
        REQUIRE(obj != nullptr);
        return lv_obj_is_hidden(obj);
    }
};

/// Holds the display's tier at one value for a test, then restores it.
class ScopedBreakpoint {
  public:
    explicit ScopedBreakpoint(int32_t tier)
        : subject_(lv_xml_get_subject(nullptr, "ui_breakpoint")) {
        REQUIRE(subject_ != nullptr);
        saved_ = lv_subject_get_int(subject_);
        lv_subject_set_int(subject_, tier);
    }
    ~ScopedBreakpoint() {
        lv_subject_set_int(subject_, saved_);
    }
    ScopedBreakpoint(const ScopedBreakpoint&) = delete;
    ScopedBreakpoint& operator=(const ScopedBreakpoint&) = delete;

  private:
    lv_subject_t* subject_;
    int32_t saved_ = 0;
};

/// The closed dropdown's text for a selection: the caption plus the value.
std::string country_label(const std::string& value) {
    return fmt::format(fmt::runtime(lv_tr("Country: {}")), value);
}

std::string shown(lv_obj_t* dropdown) {
    const char* text = lv_dropdown_get_text(dropdown);
    return std::string(text ? text : "");
}

constexpr int32_t kMediumTier = 3;

} // namespace

TEST_CASE_METHOD(CapabilityFixture, "Network settings offers only what the backend can do",
                 "[network_settings][1429][wifi_country]") {
    struct Row {
        const char* name;
        bool capable;
    };
    for (const Row& row : {Row{"a full backend", true}, Row{"a daemon-managed radio", false}}) {
        INFO(row.name);
        std::unique_ptr<WifiBackend> backend = row.capable
                                                   ? std::make_unique<WifiBackendMock>()
                                                   : std::make_unique<NoForgetNoToggleBackend>();
        NetworkSettingsOverlay overlay;
        lv_obj_t* root = open_overlay(overlay, std::move(backend));
        helix::ui::UpdateQueue::instance().drain();
        CHECK(hidden(root, "forget_network_icon") != row.capable);
        CHECK(hidden(root, "wlan_toggle") != row.capable);
        CHECK(hidden(root, "wifi_country_row") != row.capable);
    }
}

TEST_CASE_METHOD(CapabilityFixture,
                 "Network settings hints at 5 GHz under a world domain, in the set language",
                 "[network_settings][wifi_country][i18n]") {
    ScopedBreakpoint tier(kMediumTier);
    auto& settings = helix::SystemSettingsManager::instance();
    settings.set_wifi_country("");
    NetworkSettingsOverlay overlay;
    lv_obj_t* root = open_overlay(overlay, std::make_unique<WifiBackendMock>());

    CHECK_FALSE(hidden(root, "wifi_country_row"));
    lv_obj_t* dropdown = lv_obj_find_by_name(root, "wifi_country_dropdown");
    REQUIRE(dropdown != nullptr);
    // The country is read on the control lane; the label lands with the answer.
    REQUIRE(wait_until([&] { return shown(dropdown) == country_label("Not set (limited)"); }));
    CHECK(lv_dropdown_get_selected(dropdown) == 0);

    settings.set_language("ru");
    helix::ui::UpdateQueue::instance().drain();
    const std::string hint = country_label(lv_tr("Not set (limited)"));
    const std::string not_set = lv_tr("Not set");
    REQUIRE(hint != "Country: Not set (limited)");
    CHECK(shown(dropdown) == hint);
    CHECK(std::string(lv_dropdown_get_options(dropdown)).rfind(not_set + "\n", 0) == 0);
    settings.set_language("en");
}

TEST_CASE_METHOD(CapabilityFixture,
                 "Network settings shows the system's country through a language switch",
                 "[network_settings][wifi_country][i18n]") {
    auto& settings = helix::SystemSettingsManager::instance();
    settings.set_wifi_country("");
    auto backend = std::make_unique<WifiBackendMock>();
    backend->set_country_for_test("DE");
    NetworkSettingsOverlay overlay;
    lv_obj_t* root = open_overlay(overlay, std::move(backend));
    const int de = helix::wifi::country::dropdown_index("DE");
    REQUIRE(
        wait_until([&] { return lv_subject_get_int(&Access::wifi_country_index(overlay)) == de; }));
    lv_obj_t* dropdown = lv_obj_find_by_name(root, "wifi_country_dropdown");
    REQUIRE(dropdown != nullptr);
    CHECK(static_cast<int>(lv_dropdown_get_selected(dropdown)) == de);
    // Closed, it shows the code alone; the open list carries the name.
    CHECK(shown(dropdown) == country_label("DE"));

    settings.set_language("ru");
    helix::ui::UpdateQueue::instance().drain();
    CHECK(static_cast<int>(lv_dropdown_get_selected(dropdown)) == de);
    CHECK(shown(dropdown) == country_label("DE"));
    settings.set_language("en");
}

TEST_CASE_METHOD(CapabilityFixture, "Network settings leaves no language handler on its dropdown",
                 "[network_settings][wifi_country][teardown]") {
    auto overlay = std::make_unique<NetworkSettingsOverlay>();
    lv_obj_t* root = open_overlay(*overlay, std::make_unique<WifiBackendMock>());
    lv_obj_t* dropdown = lv_obj_find_by_name(root, "wifi_country_dropdown");
    REQUIRE(dropdown != nullptr);
    const void* address = overlay.get();
    REQUIRE(event_hook_installed(dropdown, address));

    SECTION("after it is destroyed") {
        overlay.reset();
    }
    SECTION("after cleanup, while the closed tree lives on") {
        overlay->cleanup();
        REQUIRE(helix::test::widget_in_tree(dropdown));
    }
    CHECK_FALSE(event_hook_installed(dropdown, address));
}

TEST_CASE_METHOD(CapabilityFixture, "Picking a country in the dropdown sets it on the radio",
                 "[network_settings][wifi_country]") {
    helix::SystemSettingsManager::instance().set_wifi_country("");
    auto owned = std::make_unique<WifiBackendMock>();
    WifiBackendMock* backend = owned.get();
    // The dropdown's XML callback routes through the process-wide overlay, so
    // this path can only be driven on that instance.
    auto& overlay = get_network_settings_overlay();
    auto previous = Access::wifi_manager(overlay);
    lv_obj_t* root = open_overlay(overlay, std::move(owned));
    lv_obj_t* dropdown = lv_obj_find_by_name(root, "wifi_country_dropdown");
    REQUIRE(dropdown != nullptr);

    lv_dropdown_set_selected(dropdown,
                             static_cast<uint32_t>(helix::wifi::country::dropdown_index("NZ")));
    lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
    // Saved once the radio accepts it.
    REQUIRE(wait_until(
        [] { return helix::SystemSettingsManager::instance().get_wifi_country() == "NZ"; }));
    std::string code;
    REQUIRE(backend->get_country(code).success());
    CHECK(code == "NZ");
    helix::SystemSettingsManager::instance().set_wifi_country("");
    overlay.cleanup();
    Access::wifi_manager(overlay) = previous;
}

TEST_CASE_METHOD(CapabilityFixture,
                 "Network settings shows WiFi isn't responding only while control is unresponsive",
                 "[network_settings][wifi_control_lane]") {
    NetworkSettingsOverlay overlay;
    lv_obj_t* root = open_overlay(overlay, std::make_unique<WifiBackendMock>());

    WifiBackend::ConnectionStatus status;
    status.connected = true;
    status.ssid = "Home";
    Access::apply_wifi_status(overlay, status);
    CHECK(hidden(root, "wifi_unresponsive_state"));

    status.unresponsive = true;
    Access::apply_wifi_status(overlay, status);
    CHECK_FALSE(hidden(root, "wifi_unresponsive_state"));
    // The rows above keep the last known state.
    CHECK_FALSE(hidden(root, "wifi_connected_state"));
}

TEST_CASE_METHOD(CapabilityFixture, "Network settings catches up once a scan finds 5 GHz",
                 "[network_settings][wifi_band]") {
    ScopedBreakpoint tier(kMediumTier);
    helix::SystemSettingsManager::instance().set_wifi_country("");
    auto five_ghz = std::make_shared<std::atomic<bool>>(false);
    NetworkSettingsOverlay overlay;
    lv_obj_t* root = open_overlay(overlay, std::make_unique<LateFiveGhzBackend>(five_ghz));
    lv_obj_t* dropdown = lv_obj_find_by_name(root, "wifi_country_dropdown");
    REQUIRE(dropdown != nullptr);
    // A 2.4 GHz-only radio loses nothing in the world domain, so no hint.
    REQUIRE(wait_until([&] { return Access::radio_country_read(overlay); }));
    REQUIRE(shown(dropdown) == country_label("Not set"));
    REQUIRE(lv_subject_get_int(&Access::wifi_only_24ghz(overlay)) == 1);

    five_ghz->store(true);
    Access::populate_network_list(overlay, {WiFiNetwork("Fast", 80, true, "WPA2", 5180)});

    CHECK(lv_subject_get_int(&Access::wifi_only_24ghz(overlay)) == 0);
    CHECK(shown(dropdown) == country_label("Not set (limited)"));
}

TEST_CASE_METHOD(CapabilityFixture,
                 "Network settings rebuilt for another radio forgets the previous radio's country",
                 "[network_settings][wifi_band]") {
    helix::SystemSettingsManager::instance().set_wifi_country("");
    // The first radio runs in the world domain, where a 5 GHz radio earns the hint.
    auto first_five_ghz = std::make_shared<std::atomic<bool>>(false);
    NetworkSettingsOverlay overlay;
    open_overlay(overlay, std::make_unique<LateFiveGhzBackend>(first_five_ghz));
    REQUIRE(wait_until([&] { return Access::radio_country_read(overlay); }));
    REQUIRE(lv_subject_get_int(&Access::wifi_only_24ghz(overlay)) == 1);

    // Rebuilt for a printer whose radio is set to DE, as a printer switch does.
    overlay.cleanup();
    auto second_five_ghz = std::make_shared<std::atomic<bool>>(true);
    auto second = std::make_unique<LateFiveGhzBackend>(second_five_ghz);
    second->set_country_for_test("DE");
    auto wm = std::make_shared<helix::WiFiManager>(std::move(second));
    wm->init_self_reference(wm);
    Access::wifi_manager(overlay) = wm;
    lv_obj_t* root = overlay.create(test_screen());
    REQUIRE(root != nullptr);
    lv_obj_t* dropdown = lv_obj_find_by_name(root, "wifi_country_dropdown");
    REQUIRE(dropdown != nullptr);

    // Until the new radio's country is read, no hint may come from the old one.
    Access::populate_network_list(overlay, {WiFiNetwork("Fast", 80, true, "WPA2", 5180)});
    CHECK(shown(dropdown) == country_label("Not set"));
}
