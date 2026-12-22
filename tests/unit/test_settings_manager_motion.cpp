// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/settings_manager.h"
#include "../../include/ui_panel_motion.h"
#include "../../include/ui_settings_motion.h"
#include "../helix_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "config.h"

#include "../catch_amalgamated.hpp"

namespace {

// Seeds the config the load path reads, then rebuilds the subject cache the
// way a printer switch does. init_subjects() is one-shot for the process, so
// the rebuild needs the deinit/init pair — and the destructor must put the
// defaults back, or every later init_subjects() call in the binary no-ops and
// reads this test's values (same hazard as test_settings_manager_scoping.cpp).
class LoadClampFixture : public HelixTestFixture {
  protected:
    helix::Config* cfg = helix::Config::get_instance();
    helix::SettingsManager& sm = helix::SettingsManager::instance();

    LoadClampFixture() {
        helix::setup_printer_data(
            *cfg,
            {{"motion", {{"jog_speed_xy", 1}, {"jog_speed_z", 999999}, {"turbo_outer", 999.0}}}});
        reload();
    }

    ~LoadClampFixture() override {
        helix::test::reset_config_singleton();
        reload();
    }

    void reload() {
        sm.deinit_subjects();
        sm.init_subjects();
    }
};

} // namespace

TEST_CASE_METHOD(LoadClampFixture, "Out-of-range motion values are clamped, loaded or set",
                 "[settings_motion]") {
    // A hand-edited settings.json.
    CHECK(sm.get_jog_speed_xy() == 60);
    CHECK(sm.get_jog_speed_z() == 60000);
    CHECK(sm.get_jog_distance(helix::JogMode::Turbo, true) == Catch::Approx(200.0f));

    sm.set_jog_speed_z(1500);
    CHECK(sm.get_jog_speed_z() == 1500);
    for (const int ask : {0, 999999}) {
        const int expected = ask == 0 ? 60 : 60000;
        sm.set_jog_speed_xy(ask);
        CHECK(sm.get_jog_speed_xy() == expected);
        sm.set_jog_speed_z(ask);
        CHECK(sm.get_jog_speed_z() == expected);
    }

    sm.set_jog_distance(helix::JogMode::Turbo, true, 25.0f);
    CHECK(sm.get_jog_distance(helix::JogMode::Turbo, true) == Catch::Approx(25.0f));
    sm.set_jog_distance(helix::JogMode::Turbo, true, 0.0f);
    CHECK(sm.get_jog_distance(helix::JogMode::Turbo, true) == Catch::Approx(0.01f));
    sm.set_jog_distance(helix::JogMode::Turbo, true, 999.0f);
    // The persisted value: the getter clamps on read and would mask the write clamp.
    CHECK(cfg->get<float>(cfg->df() + "motion/turbo_outer") == Catch::Approx(200.0f));

    sm.set_jog_distance(helix::JogMode::Fine, false, 5.0f);
    sm.reset_jog_distances();
    CHECK(sm.get_jog_distance(helix::JogMode::Fine, false) == Catch::Approx(0.1f));
}

using helix::settings::Field;
using helix::settings::keypad_bounds;

TEST_CASE_METHOD(HelixTestFixture, "keypad_bounds: each step is bounded by its pair",
                 "[settings_motion]") {
    struct Row {
        const char* name;
        Field field;
        float inner, outer, min, max;
    };
    const Row rows[] = {
        {"outer floor is the paired inner step", Field::TurboOuter, 10.0f, 50.0f, 10.0f,
         helix::settings::kJogDistanceMaxMm},
        {"inner ceiling is the paired outer step", Field::FineInner, 0.1f, 1.0f,
         helix::settings::kJogDistanceMinMm, 1.0f},
        {"equal pair, outer", Field::CoarseOuter, 5.0f, 5.0f, 5.0f,
         helix::settings::kJogDistanceMaxMm},
        {"equal pair, inner", Field::CoarseInner, 5.0f, 5.0f, helix::settings::kJogDistanceMinMm,
         5.0f},
        {"speed rows pass the slider range through", Field::JogSpeedZ, 1.0f, 500.0f, 1.0f, 500.0f},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const auto b = keypad_bounds(r.field, r.inner, r.outer);
        CHECK(b.min == Catch::Approx(r.min));
        CHECK(b.max == Catch::Approx(r.max));
    }
}
