// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_updates_channel_gate.cpp
 * @brief Which Update Channel and Automatic Updates pickers the Updates overlay
 *        shows, and what they read.
 *
 * One channel row offers Stable, Beta and Dev to every install. It is gated on
 * show_update_settings, because a firmware-managed
 * install (HELIX_DISABLE_AUTO_UPDATES) has nothing to pick between: picking a
 * channel there persists a setting nothing reads, since on_channel_changed()
 * calls check_for_updates(), which short-circuits on the same predicate.
 *
 * The subjects are driven directly rather than through the environment because
 * updates_externally_managed() caches getenv() for the life of the process. What
 * needs pinning is the XML binding's reaction to the two subject values, and that
 * is exactly what these cases exercise.
 */

#include "ui_panel_settings.h"
#include "ui_settings_updates.h"
#include "ui_wizard_summary.h"
#include "ui_wizard_telemetry.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/widget_in_tree.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "platform_info.h"
#include "system/auto_update_schedule.h"
#include "system/update_checker.h"
#include "system_settings_manager.h"

#include <lvgl.h>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using helix::settings::UpdatesSettingsOverlay;
using helix::ui::UpdateQueue;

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

    /// The option label at `index`, read back off the widget rather than the XML.
    static std::string option_at(lv_obj_t* dd, uint32_t index) {
        lv_dropdown_set_selected(dd, index);
        char buf[32] = {};
        lv_dropdown_get_selected_str(dd, buf, sizeof(buf));
        return std::string(buf);
    }

    lv_obj_t* root_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(UpdatesChannelGateFixture, "Updates overlay update-surface visibility gates",
                 "[settings][updates][update][channel]") {
    REQUIRE(root_ != nullptr);

    SECTION("every install gets the channel picker") {
        set_gates(/*update_settings=*/1);
        CHECK_FALSE(hidden("container_update_channel"));
        CHECK_FALSE(hidden("container_check_updates"));
    }

    SECTION("a build that follows only Stable hides the channel picker") {
        set_gates(/*update_settings=*/1);
        set_channels_supported(0);
        CHECK(hidden("container_update_channel"));
        CHECK_FALSE(hidden("container_check_updates"));
        set_channels_supported(1);
        CHECK_FALSE(hidden("container_update_channel"));
    }

    SECTION("firmware-managed hides the channel picker") {
        // Checking is suppressed, so the picker has nothing to pick between: it
        // goes with the rest of the update surface.
        set_gates(/*update_settings=*/0);
        CHECK(hidden("container_update_channel"));
        CHECK(hidden("container_check_updates"));
    }
}

TEST_CASE("The iOS app follows Stable whatever channel is stored",
          "[settings][updates][update][channel][ios]") {
    auto& system = SystemSettingsManager::instance();
    const int before = system.get_update_channel();
    system.set_update_channel(2);

    helix::set_app_platform_override(std::nullopt);
    CHECK(UpdateChecker::instance().get_channel() == UpdateChecker::UpdateChannel::Dev);
    helix::set_app_platform_override(helix::AppPlatform::Ios);
    CHECK(UpdateChecker::instance().get_channel() == UpdateChecker::UpdateChannel::Stable);

    helix::set_platform_override(-1);
    system.set_update_channel(before);
}

TEST_CASE_METHOD(UpdatesChannelGateFixture, "The update channel picker offers every channel",
                 "[settings][updates][update][channel]") {
    REQUIRE(root_ != nullptr);
    set_gates(/*update_settings=*/1);
    lv_obj_t* dd = dropdown("row_update_channel");
    // /update/channel is the picker's index.
    REQUIRE(lv_dropdown_get_option_count(dd) == 3);
    CHECK(option_at(dd, 0) == "Stable");
    CHECK(option_at(dd, 1) == "Beta");
    CHECK(option_at(dd, 2) == "Dev");
}

TEST_CASE_METHOD(UpdatesChannelGateFixture, "Update channel picker shows the channel it is given",
                 "[settings][updates][update][channel]") {
    REQUIRE(root_ != nullptr);
    set_gates(/*update_settings=*/1);
    for (const int channel : {1, 0, 2}) {
        UpdatesSettingsOverlay::sync_update_channel_rows(root_, channel);
        INFO("channel " << channel);
        CHECK(lv_dropdown_get_selected(dropdown("row_update_channel")) ==
              static_cast<uint32_t>(channel));
    }
}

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

namespace {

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

} // namespace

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
