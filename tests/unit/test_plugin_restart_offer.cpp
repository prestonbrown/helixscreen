// SPDX-License-Identifier: GPL-3.0-or-later
// A companion's include repair rewrites Klipper's SAVE_CONFIG block without the
// user touching Settings; the screen offers the restart once per pending restart.

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_restart_offer_scope.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix_plugin_features.h"
#include "plugin_status_refresh.h"
#include "print_lifecycle_state.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

PluginFeatureMap companions_map(const std::string& restart_message, int version = 1) {
    PluginFeatureMap features;
    PluginFeatureEntry entry;
    entry.version = version;
    entry.available = true;
    entry.enabled = true;
    entry.restart_message = restart_message;
    features["klipper_companions"] = entry;
    return features;
}

struct RestartOfferFx : LVGLUITestFixture {
    ConfigRestartOfferScope scope;
    std::vector<std::string> offers;
    std::unique_ptr<PluginStatusRefresh> refresh;

    RestartOfferFx() {
        get_printer_state().set_helix_plugin_installed(true);
        drain();
        refresh = std::make_unique<PluginStatusRefresh>(
            [this](const std::string& message) { offers.push_back(message); });
    }
    ~RestartOfferFx() override {
        refresh.reset();
        lv_subject_set_int(get_printer_state().print_state().get_print_lifecycle_subject(),
                           static_cast<int>(PrintState::Idle));
        get_printer_state().set_helix_plugin_features({});
        get_printer_state().set_helix_plugin_installed(false);
        drain();
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }
    void read(PluginFeatureMap features, FeatureAnnounce announce) {
        get_printer_state().set_helix_plugin_features(std::move(features), announce);
        drain(); // the features land and bump the probe sequence
        drain(); // the observer's handler runs
    }
};

} // namespace

TEST_CASE("a companion's restart_required reaches the feature entry",
          "[plugin_feature][restart_offer]") {
    const nlohmann::json status = {
        {"features",
         {{"klipper_companions",
           {{"version", 1},
            {"available", true},
            {"enabled", true},
            {"companions",
             {{"helix_pa_gauge",
               {{"installed", true}, {"restart_required", true}, {"message", "merged 2 blocks"}}},
              {"other", {{"installed", true}}}}}}}}}};
    const PluginFeatureMap features = parse_plugin_features(status);
    CHECK(features.at("klipper_companions").restart_message == "merged 2 blocks");
    CHECK(plugin_restart_message(features) == "merged 2 blocks");

    // A module linked since Klipper started loads only at the next restart.
    const nlohmann::json linked = {
        {"features",
         {{"klipper_companions",
           {{"version", 1},
            {"companions",
             {{"helix_lane_pa", {{"installed", true}, {"restart_pending", true}}}}}}}}}};
    CHECK_FALSE(plugin_restart_message(parse_plugin_features(linked)).empty());

    const nlohmann::json loaded = {
        {"features",
         {{"klipper_companions",
           {{"version", 1},
            {"companions",
             {{"helix_lane_pa", {{"installed", true}, {"restart_pending", false}}}}}}}}}};
    CHECK(plugin_restart_message(parse_plugin_features(loaded)).empty());
}

TEST_CASE_METHOD(RestartOfferFx, "a pending restart is offered once, and again after a reconnect",
                 "[plugin_feature][restart_offer]") {
    read(companions_map(""), FeatureAnnounce::NewConnection);
    CHECK(offers.empty());

    read(companions_map("merged"), FeatureAnnounce::IfChanged);
    REQUIRE(offers.size() == 1);
    CHECK(offers[0] == "merged");

    // The same pending restart, read again or changed in an unrelated field.
    read(companions_map("merged"), FeatureAnnounce::IfChanged);
    read(companions_map("merged", 2), FeatureAnnounce::IfChanged);
    CHECK(offers.size() == 1);

    // A toggle's or a profile write's re-read is not a new connection.
    read(companions_map("merged", 2), FeatureAnnounce::Always);
    CHECK(offers.size() == 1);

    // A new connection reads the plugin again: still pending, so offered again.
    read(companions_map("merged", 2), FeatureAnnounce::NewConnection);
    CHECK(offers.size() == 2);

    // Klipper restarted: nothing pending; the next pending restart is offered.
    read(companions_map(""), FeatureAnnounce::IfChanged);
    CHECK(offers.size() == 2);
    read(companions_map("merged again"), FeatureAnnounce::IfChanged);
    REQUIRE(offers.size() == 3);
    CHECK(offers[2] == "merged again");
}

TEST_CASE_METHOD(RestartOfferFx, "a pending restart waits for the job to end",
                 "[plugin_feature][restart_offer]") {
    auto& print = get_printer_state().print_state();
    lv_subject_set_int(print.get_print_lifecycle_subject(), static_cast<int>(PrintState::Printing));
    drain();
    read(companions_map("merged"), FeatureAnnounce::NewConnection);
    CHECK(offers.empty());

    lv_subject_set_int(print.get_print_lifecycle_subject(), static_cast<int>(PrintState::Paused));
    drain();
    read(companions_map("merged"), FeatureAnnounce::NewConnection);
    CHECK(offers.empty());

    lv_subject_set_int(print.get_print_lifecycle_subject(), static_cast<int>(PrintState::Idle));
    drain();
    drain();
    REQUIRE(offers.size() == 1);
    CHECK(offers[0] == "merged");
}
