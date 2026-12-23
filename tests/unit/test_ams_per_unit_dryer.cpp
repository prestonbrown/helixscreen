// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/qidi_box_test_access.h"
#include "ams_backend_qidi.h"
#include "ams_state.h"
#include "test_helpers/backend_harness.h"

#include <ctime>
#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;
using json = nlohmann::json;

// Build a 2-box QIDI backend with box1 actively drying and box2 idle.
static std::unique_ptr<helix::test::StartedBackend<AmsBackendQidi>> make_two_box_qidi_one_drying() {
    auto backend = std::make_unique<helix::test::StartedBackend<AmsBackendQidi>>();
    fire_vars(*backend, json{{"box_count", 2}});
    QidiBoxTestAccess::set_clock(*backend, [] { return std::time_t{1'000'000}; });
    QidiBoxTestAccess::set_drying_timer_supported(*backend, true);
    backend->fire_status(
        json{{"heater_generic heater_box1", json{{"temperature", 48.0}, {"target", 55.0}}},
             {"heater_generic heater_box2", json{{"temperature", 24.0}, {"target", 0.0}}}});
    QidiBoxTestAccess::apply_box_extras(
        *backend, json{{"box_drying_state", json{{"box1", json{{"end_time", 1'000'000 + 30 * 60}}},
                                                 {"box2", json{{"end_time", 0}}}}}});
    return backend;
}

TEST_CASE_METHOD(LVGLTestFixture, "A drying box shows on its own unit's dryer subjects only",
                 "[ams][dryer][multi-unit][fanout][mirror][detail]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    ams.set_backend(make_two_box_qidi_one_drying());
    for (const int unit : {0, 1}) {
        CAPTURE(unit);
        const int drying = unit == 0 ? 1 : 0;
        ams.set_dryer_mirror_unit(unit);
        ams.sync_from_backend();
        ams.set_detail_env_unit(unit);
        lv_subject_t* per_unit = ams.get_env_ind_drying_active_subject(unit);
        REQUIRE(per_unit != nullptr);
        CHECK(lv_subject_get_int(per_unit) == drying);
        CHECK(lv_subject_get_int(ams.get_dryer_active_subject()) == drying);
        CHECK(lv_subject_get_int(ams.get_env_ind_detail_drying_active_subject()) == drying);
    }
    ams.deinit_subjects();
}
