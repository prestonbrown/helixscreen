// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_upgrade_banner.cpp
 * @brief UpgradeBanner's XML dismiss callback reaches the banner that owns it.
 */

#include "../test_fixtures.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "printer_state.h"
#include "system/update_checker.h"
#include "test_helpers/printer_state_test_access.h"
#include "test_helpers/update_checker_test_access.h"
#include "upgrade_banner.h"
#include "upgrade_nudge.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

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

} // namespace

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

namespace {

int badge_value() {
    auto* subject = lv_xml_get_subject(nullptr, "upgrade_settings_badge");
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

} // namespace

TEST_CASE_METHOD(UpgradeBannerFixture,
                 "upgrade banner: settings badge is 1 for an update at Normal",
                 "[upgrade-banner][updates]") {
    set_nudge("normal", "");
    banner.init();
    CHECK(badge_value() == 1);
}

TEST_CASE_METHOD(UpgradeBannerFixture, "upgrade banner: settings badge is 0 at Off",
                 "[upgrade-banner][updates]") {
    set_nudge("off", "");
    banner.init();
    CHECK(badge_value() == 0);
}

TEST_CASE_METHOD(UpgradeBannerFixture, "upgrade banner: settings badge is 0 with no update",
                 "[upgrade-banner][updates]") {
    set_nudge("normal", "");
    UpdateChecker::instance().clear_cache();
    banner.init();
    CHECK(badge_value() == 0);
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
