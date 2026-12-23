// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_settings.h"
#include "ui_settings_updates.h"
#include "ui_wizard_summary.h"
#include "ui_wizard_telemetry.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/update_checker_test_access.h"
#include "../test_helpers/widget_in_tree.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "app_globals.h"
#include "config.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "platform_info.h"
#include "printer_state.h"
#include "system/auto_update_schedule.h"
#include "system/update_checker.h"
#include "system_settings_manager.h"
#include "test_helpers/printer_state_test_access.h"
#include "upgrade_banner.h"
#include "upgrade_nudge.h"
#include "version.h"

#include <spdlog/fmt/fmt.h>

#include <lvgl.h>
#include <optional>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using helix::ChannelRead;
using helix::pick_channel_release;
using helix::SystemSettingsManager;
using helix::ui::UpdateQueue;
using namespace helix;

namespace {

/// Builds the real Updates overlay from production XML.
///
/// SettingsPanel::init_subjects() is what registers show_update_settings,
/// updates_firmware_managed and updates_unavailable, and it must run before
/// lv_xml_create() or the bindings resolve to nothing and the tree under
/// assertion is not the production one.
struct UpdatesChannelGateFixture : public LVGLUITestFixture {
    UpdatesChannelGateFixture() {
        helix::test::xml_stand_in("platform_update_channels_supported", 1);
        get_global_settings_panel().init_subjects();
        helix::settings::get_updates_settings_overlay().init_subjects();
        // XML binds an event callback by name when the tree is created, so the
        // callbacks are registered first or the rows' events reach nothing.
        helix::settings::get_updates_settings_overlay().register_callbacks();
        root_ = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "settings_updates_overlay", nullptr));
    }

    ~UpdatesChannelGateFixture() override {
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        root_ = nullptr;
        UpdateQueue::instance().drain();
        get_global_settings_panel().deinit_subjects();
        UpdateQueue::instance().drain();
    }

    /// Drive the channel-support subject, then let the observers land.
    void set_channels_supported(int supported) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "platform_update_channels_supported");
        REQUIRE(s != nullptr);
        lv_subject_set_int(s, supported);
        process_lvgl(10);
    }

    /// Drive the gate subject, then let the observers land.
    void set_gates(int update_settings) {
        lv_subject_t* u = lv_xml_get_subject(nullptr, "show_update_settings");
        REQUIRE(u != nullptr);
        lv_subject_set_int(u, update_settings);
        process_lvgl(10);
    }

    /// Hidden itself or by any ancestor: the channel row hides with its shared wrapper.
    bool hidden(const char* name) const {
        REQUIRE(root_ != nullptr);
        lv_obj_t* obj = lv_obj_find_by_name(root_, name);
        REQUIRE(obj != nullptr);
        for (; obj != nullptr; obj = lv_obj_get_parent(obj)) {
            if (lv_obj_is_hidden(obj)) {
                return true;
            }
        }
        return false;
    }

    lv_obj_t* dropdown(const char* row_name) const {
        REQUIRE(root_ != nullptr);
        lv_obj_t* row = lv_obj_find_by_name(root_, row_name);
        REQUIRE(row != nullptr);
        lv_obj_t* dd = lv_obj_find_by_name(row, "dropdown");
        REQUIRE(dd != nullptr);
        return dd;
    }

    lv_obj_t* root_ = nullptr;
};

/// Makes the Automatic Updates section eligible, with or without Install overnight.
void show_auto_update_rows(int overnight_available) {
    for (const auto& [name, value] : {std::pair<const char*, int>{"show_update_settings", 1},
                                      {"updates_unavailable", 0},
                                      {"updates_firmware_managed", 0},
                                      {"auto_update_overnight_available", overnight_available}}) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        lv_subject_set_int(subject, value);
    }
}

ChannelRead served(const std::string& version) {
    ChannelRead read;
    read.ok = true;
    read.info.version = version;
    read.info.tag_name = "v" + version;
    read.info.signature_verified = true;
    return read;
}

ChannelRead failed(const std::string& error) {
    ChannelRead read;
    read.error = error;
    return read;
}

std::string version_text(UpdateChecker& c) {
    return lv_subject_get_string(c.version_text_subject());
}

void land(UpdateChecker& c, UpdateChecker::Status status,
          std::optional<UpdateChecker::ReleaseInfo> info = std::nullopt,
          const std::string& error = "") {
    UpdateCheckerTestAccess::report_result(c, status, std::move(info), error);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

UpdateChecker::ReleaseInfo release(const std::string& version, bool downgrade = false) {
    UpdateChecker::ReleaseInfo info;
    info.version = version;
    info.is_downgrade = downgrade;
    return info;
}

/// An aggressive nudge with a newer release cached and nothing dismissed, so
/// should_show_banner() answers true.
class UpgradeBannerFixture : public XMLTestFixture {
  public:
    UpgradeBannerFixture() {
        PrinterStateTestAccess::reset(get_printer_state());
        get_printer_state().init_subjects(false);
        UpdateChecker::instance().init();
        UpdateCheckerTestAccess::seed_available_update(UpdateChecker::instance());
        set_nudge("aggressive", "");
        register_component("components/upgrade_banner");
    }

    ~UpgradeBannerFixture() override {
        banner.shutdown();
        set_nudge("off", "");
        UpdateChecker::instance().clear_cache();
        helix::ui::UpdateQueue::instance().drain();
        PrinterStateTestAccess::reset(get_printer_state());
        get_printer_state().init_subjects(false);
    }

    static void set_nudge(const char* intensity, const char* dismissed) {
        auto* cfg = Config::get_instance();
        cfg->set<std::string>("/upgrade_nudge/intensity", intensity);
        cfg->set<std::string>("/upgrade_nudge/dismissed_version", dismissed);
        UpgradeNudge::instance().reload();
    }

    static lv_obj_t* find(const char* name) {
        return lv_obj_find_by_name(lv_layer_top(), name);
    }

    UpgradeBanner banner;
};

int badge_value() {
    auto* subject = lv_xml_get_subject(nullptr, "upgrade_settings_badge");
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

} // namespace

// Which Update Channel and Automatic Updates pickers the Updates overlay
// shows, and what they read.
//
// One channel row offers Stable, Beta and Dev to every install. It is gated on
// show_update_settings, because a firmware-managed
// install (HELIX_DISABLE_AUTO_UPDATES) has nothing to pick between: picking a
// channel there persists a setting nothing reads, since on_channel_changed()
// calls check_for_updates(), which short-circuits on the same predicate.
//
// The subjects are driven directly rather than through the environment because
// updates_externally_managed() caches getenv() for the life of the process. What
// needs pinning is the XML binding's reaction to the two subject values, and that
// is exactly what these cases exercise.

TEST_CASE_METHOD(UpdatesChannelGateFixture,
                 "The wizard's update channel rows show the channel and set it",
                 "[wizard][updates][update][channel]") {
    auto& system = SystemSettingsManager::instance();
    const int before = system.get_update_channel();
    set_gates(/*update_settings=*/1);
    helix::wizard::Step* steps[] = {get_wizard_telemetry_step(), get_wizard_summary_step()};
    for (helix::wizard::Step* step : steps) {
        system.set_update_channel(1);
        step->init_subjects();
        step->register_callbacks();
        lv_obj_t* screen = step->create(test_screen());
        REQUIRE(screen != nullptr);
        process_lvgl(10);
        lv_obj_t* row = lv_obj_find_by_name(screen, "row_update_channel");
        REQUIRE(row != nullptr);
        lv_obj_t* dd = lv_obj_find_by_name(row, "dropdown");
        REQUIRE(dd != nullptr);
        CHECK(lv_dropdown_get_selected(dd) == 1);

        lv_dropdown_set_selected(dd, 0);
        lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
        CHECK(system.get_update_channel() == 0);
        step->cleanup();
        lv_obj_delete(screen);
        UpdateQueue::instance().drain();
    }
    system.set_update_channel(before);
}

TEST_CASE_METHOD(UpdatesChannelGateFixture,
                 "Automatic Updates offers Install overnight only where it is available",
                 "[settings][updates][auto_update]") {
    REQUIRE(root_ != nullptr);
    auto& system = SystemSettingsManager::instance();
    const int before = system.get_auto_update_mode();
    const int overnight = static_cast<int>(helix::update::AutoUpdateMode::InstallOvernight);

    SECTION("without it, the picker has no Install overnight entry") {
        show_auto_update_rows(0);
        process_lvgl(10);
        CHECK_FALSE(hidden("container_auto_update_mode"));
        CHECK(hidden("container_auto_update_mode_overnight"));
        lv_obj_t* dd = dropdown("row_auto_update_mode");
        CHECK(lv_dropdown_get_option_count(dd) == 2);

        lv_dropdown_set_selected(dd, 0);
        lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
        CHECK(system.get_auto_update_mode() ==
              static_cast<int>(helix::update::AutoUpdateMode::Off));
    }

    SECTION("without it, a stored Install overnight shows as Download and ask") {
        show_auto_update_rows(0);
        system.set_auto_update_mode(overnight);
        process_lvgl(10);
        CHECK(lv_dropdown_get_selected(dropdown("row_auto_update_mode")) ==
              static_cast<uint32_t>(helix::update::AutoUpdateMode::DownloadAndAsk));
    }

    SECTION("with it, Install overnight can be picked and stored") {
        show_auto_update_rows(1);
        process_lvgl(10);
        CHECK(hidden("container_auto_update_mode"));
        CHECK_FALSE(hidden("container_auto_update_mode_overnight"));
        lv_obj_t* dd = dropdown("row_auto_update_mode_overnight");
        REQUIRE(lv_dropdown_get_option_count(dd) == 3);

        lv_dropdown_set_selected(dd, static_cast<uint32_t>(overnight));
        lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
        CHECK(system.get_auto_update_mode() == overnight);
    }

    system.set_auto_update_mode(before);
}

// The Beta channel reads the beta and stable manifests and offers the newer, so a
// graduated stable release reaches the beta fleet even while the beta manifest
// still names the last beta (prestonbrown/helixscreen#2205).

TEST_CASE("Beta offers its own manifest when it is ahead of stable",
          "[update_checker][channel][2205]") {
    const auto picked = pick_channel_release("1.1.0", {served("1.2.0-beta.1"), served("1.1.1")});
    REQUIRE(picked.ok);
    CHECK(picked.info.version == "1.2.0-beta.1");

    // Both behind the install (a device switched over from Dev): the newer of the two
    // is still the offer, and the outcome marks it a downgrade, never auto-notified.
    const auto behind =
        pick_channel_release("1.2.0-alpha.3", {served("1.1.0-beta.5"), served("1.1.1")});
    REQUIRE(behind.ok);
    CHECK(behind.info.version == "1.1.1");
    CHECK(helix::decide_check_outcome("1.2.0-alpha.3", behind.info, {}).is_downgrade);
}

TEST_CASE("A half-read Beta check never offers a downgrade, and both failing reports beta's error",
          "[update_checker][channel][2205]") {
    // On 1.1.1 with stable unreachable, the stale beta manifest alone would read as a
    // downgrade the full answer (stable 1.1.1, Same) never offers. The failure stands.
    auto picked = pick_channel_release("1.1.1", {served("1.1.0-beta.5"), failed("stable down")});
    CHECK_FALSE(picked.ok);
    CHECK(picked.error == "stable down");

    // Up to date by the one answer is not up to date by both: still the failure.
    picked = pick_channel_release("1.1.1", {failed("beta down"), served("1.1.1")});
    CHECK_FALSE(picked.ok);
    CHECK(picked.error == "beta down");

    picked = pick_channel_release("1.1.0", {failed("beta down"), failed("stable down")});
    CHECK_FALSE(picked.ok);
    CHECK(picked.error == "beta down");
}

TEST_CASE("Beta's GitHub fallback offers a beta-line release, never a devel-line alpha",
          "[update_checker][channel][2205]") {
    CHECK(helix::is_beta_line_version("1.2.0-beta.1"));
    CHECK(helix::is_beta_line_version("1.1.0-rc.2"));
    CHECK(helix::is_beta_line_version("1.1.1"));
    CHECK_FALSE(helix::is_beta_line_version("1.2.0-alpha.1"));
    CHECK_FALSE(helix::is_beta_line_version("not-a-version"));

    auto release = [](const char* tag, bool prerelease) {
        return std::string(R"({"tag_name": ")") + tag + R"(", "draft": false, "prerelease": )" +
               (prerelease ? "true" : "false") + R"(, "body": "", "assets": []})";
    };
    UpdateChecker::ReleaseInfo info;
    std::string error;

    // The alpha is skipped, and the highest beta-line version wins over list order.
    REQUIRE(helix::parse_github_beta_release("[" + release("v1.2.0-alpha.1", true) + "," +
                                                 release("v1.1.0-beta.3", true) + "," +
                                                 release("v1.1.1", false) + "]",
                                             info, error, {}));
    CHECK(info.version == "1.1.1");
    REQUIRE(helix::parse_github_beta_release("[" + release("v1.1.1", false) + "," +
                                                 release("v1.2.0-beta.1", true) + "]",
                                             info, error, {}));
    CHECK(info.version == "1.2.0-beta.1");

    // No beta-line prerelease: the newest release, not the alpha.
    REQUIRE(helix::parse_github_beta_release("[" + release("v1.2.0-alpha.1", true) + "," +
                                                 release("v1.1.1", false) + "]",
                                             info, error, {}));
    CHECK(info.version == "1.1.1");

    // The stuck fleet with R2 beta unreachable: the fallback's 1.1.1 ties stable's signed
    // 1.1.1, and the signed one is offered.
    ChannelRead fallback;
    fallback.ok = true;
    fallback.info = info;
    auto stable = served("1.1.1");
    const auto picked = pick_channel_release("1.1.0", {fallback, stable});
    REQUIRE(picked.ok);
    CHECK(picked.info.signature_verified);

    CHECK_FALSE(helix::parse_github_beta_release("{}", info, error, {}));
}

// update_version_text is a subject string, so nothing re-translates it the way
// LVGL re-translates a label: it has to be re-rendered from the last check's
// result when the language changes (prestonbrown/helixscreen#1023).

TEST_CASE_METHOD(LVGLTestFixture, "update_version_text follows a runtime language change",
                 "[update_checker][subjects][i18n]") {
    struct Row {
        std::optional<UpdateChecker::Status> status; // empty = no check yet
        std::optional<UpdateChecker::ReleaseInfo> info;
        const char* error;
        std::string english;
        std::string german;
    };
    const std::string installed = fmt::format("Version {}", HELIX_VERSION);
    using Status = UpdateChecker::Status;
    const auto row = GENERATE_COPY(values<Row>({
        {std::nullopt, std::nullopt, "", installed, installed},
        {Status::UpToDate, std::nullopt, "", "Up to date", "Aktuell"},
        {Status::UpdateAvailable, release("9.9.9"), "", "v9.9.9 available", "v9.9.9 verfügbar"},
        {Status::UpdateAvailable, release("1.0.0", true), "", "Switch to v1.0.0",
         "Zu v1.0.0 wechseln"},
        {Status::Error, std::nullopt, "timeout", "Error: timeout", "Fehler: timeout"},
    }));
    CAPTURE(row.english);

    auto& checker = UpdateChecker::instance();
    checker.clear_cache();
    checker.init();
    auto& settings = SystemSettingsManager::instance();
    settings.init_subjects();
    settings.set_language("en");

    if (row.status) {
        land(checker, *row.status, row.info, row.error);
        REQUIRE(version_text(checker) == row.english);
    }
    settings.set_language("de");
    CHECK(version_text(checker) == row.german);

    settings.set_language("en");
    checker.clear_cache();
    checker.shutdown();
}

// UpgradeBanner's XML dismiss callback reaches the banner that owns it.

TEST_CASE_METHOD(UpgradeBannerFixture, "upgrade banner: dismiss hides the banner that owns it",
                 "[upgrade-banner][updates]") {
    REQUIRE(UpgradeNudge::instance().should_show_banner());

    banner.init();
    lv_obj_t* root = find("upgrade_banner");
    REQUIRE(root != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(root));

    lv_obj_t* dismiss = find("upgrade_banner_dismiss_btn");
    REQUIRE(dismiss != nullptr);
    lv_obj_send_event(dismiss, LV_EVENT_CLICKED, nullptr);

    CHECK(lv_obj_is_hidden(root));
}

TEST_CASE_METHOD(UpgradeBannerFixture, "upgrade banner: settings badge follows intensity changes",
                 "[upgrade-banner][updates]") {
    set_nudge("off", "");
    banner.init();
    REQUIRE(badge_value() == 0);

    set_nudge("normal", "");
    banner.refresh();
    CHECK(badge_value() == 1);

    set_nudge("off", "");
    banner.refresh();
    CHECK(badge_value() == 0);
}
