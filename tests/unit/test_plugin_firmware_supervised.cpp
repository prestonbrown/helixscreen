// SPDX-License-Identifier: GPL-3.0-or-later
// Under firmware management the firmware owns Klipper's configuration, so the
// features that work by editing printer.cfg are neither used nor switchable.

#include "../lvgl_ui_test_fixture.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix_plugin_features.h"
#include "pa_calibration.h"
#include "platform_info.h"
#include "printer_plugin_status_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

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

    int pa_gauge_mode() {
        return switch_mode(pacal::kPaGaugeFeature);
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
                 "[plugin_feature][firmware_supervised]") {
    auto& state = get_printer_state().plugin_status_state();
    set_firmware_supervised_override(0);
    state.set_features(state.features());
    CHECK(state.plugin_feature(pacal::kPaGaugeFeature, 1) == PluginFeatureState::Ready);
    CHECK(pa_gauge_mode() == static_cast<int>(PluginSwitchMode::Switch));

    set_firmware_supervised_override(1);
    state.set_features(state.features());
    CHECK(state.plugin_feature(pacal::kPaGaugeFeature, 1) == PluginFeatureState::Absent);
    CHECK(pa_gauge_mode() == static_cast<int>(PluginSwitchMode::Hidden));
    // A feature that edits nothing in printer.cfg is unaffected.
    CHECK(state.plugin_feature("print_hooks", 1) == PluginFeatureState::Ready);
}

TEST_CASE_METHOD(SupervisedFx,
                 "a firmware package recognized by where it runs also owns the config",
                 "[plugin_feature][firmware_supervised]") {
    // PAXX on a Snapmaker U1 exports no HELIX_FIRMWARE_MANAGED.
    auto& state = get_printer_state().plugin_status_state();
    set_firmware_supervised_override(0);
    set_external_updates_default_override(1);
    state.set_features(state.features());
    CHECK(state.plugin_feature(pacal::kPaGaugeFeature, 1) == PluginFeatureState::Absent);
    CHECK(pa_gauge_mode() == static_cast<int>(PluginSwitchMode::Hidden));
}

TEST_CASE_METHOD(SupervisedFx, "the lane PA companion has a switch the user can turn on",
                 "[plugin_feature][firmware_supervised][lane_pa]") {
    auto& state = get_printer_state().plugin_status_state();
    set_firmware_supervised_override(0);
    state.set_features(state.features());
    CHECK(switch_mode(lane_pa::kLanePaFeature) == static_cast<int>(PluginSwitchMode::Switch));

    set_firmware_supervised_override(1);
    state.set_features(state.features());
    CHECK(switch_mode(lane_pa::kLanePaFeature) == static_cast<int>(PluginSwitchMode::Hidden));
}
