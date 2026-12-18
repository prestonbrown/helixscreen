// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_telemetry_bounces.cpp
 * @brief A dismissal the dialog or overlay declined is not the user's close:
 *        only the close a backdrop tap, ESC or back press actually caused counts
 *        toward a bounce.
 */

#include "ui_modal.h"
#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/telemetry_test_fixture.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "system/telemetry_manager.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;

namespace {

/// A dialog that stays up on a backdrop tap, as one does while it reports work in progress.
class StayUpModal : public Modal {
  public:
    const char* get_name() const override {
        return "StayUp";
    }
    const char* component_name() const override {
        return "modal_dialog";
    }
    using Modal::on_ok;

  protected:
    void on_backdrop_tap() override {}
};

class BounceFixture : public LVGLUITestFixture {
  protected:
    BounceFixture() {
        auto& tm = TelemetryManager::instance();
        tm.set_enabled(true);
        tm.notify_panel_changed("home");
    }

    static json reported(const char* map) {
        json total = json::object();
        for (const auto& e : TelemetryManager::instance().get_queue_snapshot()) {
            if (e.value("event", "") == "panel_usage" && e.contains(map)) {
                total.update(e[map]);
            }
        }
        return total;
    }

    TelemetryTestFixture telemetry_;
};

} // namespace

TEST_CASE_METHOD(BounceFixture,
                 "Bounces: a button press after a declined backdrop tap is no dismissal",
                 "[telemetry][panel_usage][bounce]") {
    StayUpModal modal;
    REQUIRE(modal.show(test_screen()));
    lv_obj_send_event(modal.backdrop(), LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    REQUIRE(modal.is_visible());
    modal.on_ok();
    process_lvgl(50);
    REQUIRE_FALSE(modal.is_visible());

    TelemetryManager::instance().record_panel_usage();
    CHECK(reported("modal_opens") == json{{"modal_dialog", 1}});
    CHECK(reported("modal_bounces").empty());
}

TEST_CASE_METHOD(BounceFixture, "Bounces: a declined back press leaves nothing for a later close",
                 "[telemetry][panel_usage][bounce]") {
    auto& nav = NavigationManager::instance();
    auto& settings = helix::DisplaySettingsManager::instance();
    const bool animations_were_enabled = settings.get_animations_enabled();
    settings.set_animations_enabled(false);

    lv_obj_t* home = lv_obj_create(test_screen());
    lv_obj_t* panels_by_id[kUiPanelCount] = {nullptr};
    panels_by_id[static_cast<int>(PanelId::Home)] = home;
    nav.set_panels(panels_by_id);
    NavigationManagerTestAccess::set_panel_stack(nav, {home});
    lv_obj_t* root = lv_obj_create(test_screen());
    lv_obj_set_name(root, "acme_overlay");
    nav.register_overlay_instance(root, nullptr);
    lv_xml_register_event_cb(nullptr, "test_back_declines", [](lv_event_t*) {});
    const char* attrs[] = {"back_button_callback", "test_back_declines", nullptr};
    lv_obj_t* header = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "header_bar", attrs));
    REQUIRE(header != nullptr);

    nav.push_overlay(root);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(nav.is_panel_on_top(root));
    // The header's back callback declines: nothing pops in this click.
    lv_obj_send_event(lv_obj_find_by_name(header, "back_button"), LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    nav.close_overlay(root);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    process_lvgl(50);
    REQUIRE_FALSE(nav.is_panel_on_top(root));

    lv_obj_delete(header);
    nav.unregister_overlay_instance(root);
    settings.set_animations_enabled(animations_were_enabled);

    TelemetryManager::instance().record_panel_usage();
    CHECK(reported("overlay_visits") == json{{"acme_overlay", 1}});
    CHECK(reported("overlay_bounces").empty());
}
