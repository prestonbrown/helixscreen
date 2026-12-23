// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_restart_offer_scope.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix_plugin_features.h"
#include "pa_calibration.h"
#include "platform_info.h"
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

// A companion's include repair rewrites Klipper's SAVE_CONFIG block without the
// user touching Settings; the screen offers the restart once per pending restart.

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
    for (const bool pending : {true, false}) {
        CAPTURE(pending);
        const nlohmann::json linked = {
            {"features",
             {{"klipper_companions",
               {{"version", 1},
                {"companions",
                 {{"helix_lane_pa", {{"installed", true}, {"restart_pending", pending}}}}}}}}}};
        CHECK(plugin_restart_message(parse_plugin_features(linked)).empty() != pending);
    }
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

// Under firmware management the firmware owns Klipper's configuration, so the
// features that work by editing printer.cfg are neither used nor switchable.

namespace {

struct SupervisedFx : LVGLUITestFixture {
    SupervisedFx() {
        get_printer_state().set_helix_plugin_installed(true);
        PluginFeatureMap features;
        PluginFeatureEntry entry;
        entry.version = 1;
        entry.available = true;
        entry.enabled = true;
        features["pa_gauge"] = entry;
        features["print_hooks"] = entry;
        features["lane_pa"] = entry;
        get_printer_state().set_helix_plugin_features(features);
        helix::ui::UpdateQueue::instance().drain();
    }
    ~SupervisedFx() override {
        set_firmware_supervised_override(-1);
        set_external_updates_default_override(-1);
        get_printer_state().set_helix_plugin_features({});
        get_printer_state().set_helix_plugin_installed(false);
        helix::ui::UpdateQueue::instance().drain();
    }

    int switch_mode(const char* feature) {
        auto& state = get_printer_state().plugin_status_state();
        for (size_t i = 0; i < kPluginSwitchFeatures.size(); ++i) {
            if (std::string(kPluginSwitchFeatures[i].name) == feature) {
                return lv_subject_get_int(state.get_switch_mode_subject(i));
            }
        }
        return -1;
    }
};

} // namespace

TEST_CASE_METHOD(SupervisedFx, "a feature that edits printer.cfg is off where the firmware owns it",
                 "[plugin_feature][firmware_supervised][lane_pa]") {
    struct Row {
        const char* name;
        int supervised;
        int external_updates;
        bool owned;
    };
    const Row rows[] = {
        {"nothing owns the config", 0, -1, false},
        {"firmware supervised", 1, -1, true},
        // PAXX on a Snapmaker U1 exports no HELIX_FIRMWARE_MANAGED.
        {"recognized by where it runs", 0, 1, true},
    };
    auto& state = get_printer_state().plugin_status_state();
    for (const Row& row : rows) {
        INFO(row.name);
        set_firmware_supervised_override(row.supervised);
        set_external_updates_default_override(row.external_updates);
        state.set_features(state.features());
        CHECK(state.plugin_feature(pacal::kPaGaugeFeature, 1) ==
              (row.owned ? PluginFeatureState::Absent : PluginFeatureState::Ready));
        const int mode =
            static_cast<int>(row.owned ? PluginSwitchMode::Hidden : PluginSwitchMode::Switch);
        CHECK(switch_mode(pacal::kPaGaugeFeature) == mode);
        CHECK(switch_mode(lane_pa::kLanePaFeature) == mode);
        // A feature that edits nothing in printer.cfg is unaffected.
        CHECK(state.plugin_feature("print_hooks", 1) == PluginFeatureState::Ready);
    }
}
