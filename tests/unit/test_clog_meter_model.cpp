// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "clog_meter_model.h"
#include "core/subject.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

struct Subjects {
    helix::Subject mode, value, warning, danger, peak, peak_lo;
    Subjects() {
        mode.init_int(0);
        value.init_int(0);
        warning.init_int(0);
        danger.init_int(0);
        peak.init_int(0);
        peak_lo.init_int(0);
    }
    ClogMeterFeed feed(const SubjectLifetime& life, bool with_peak_lo) {
        return {&mode, &value, &warning, &danger, &peak, with_peak_lo ? &peak_lo : nullptr, life};
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "clog meter model carries each end's worst reading",
                 "[ams][clog][clog_meter_model]") {
    Subjects subjects;
    const auto life = std::make_shared<bool>(true);
    int changes = 0;

    SECTION("a feed with a low-end peak reports it, and a change in it is announced") {
        ClogMeterModel model([&](const ClogMeterSample&) { ++changes; }, subjects.feed(life, true));
        lv_subject_set_int(&subjects.peak, 62);
        lv_subject_set_int(&subjects.peak_lo, 30);
        CHECK(model.sample().peak_pct == 62);
        CHECK(model.sample().peak_lo_pct == 30);
        CHECK(changes == 2);
    }

    SECTION("a feed without one draws no low-end peak and still works") {
        ClogMeterModel model([&](const ClogMeterSample&) { ++changes; },
                             subjects.feed(life, false));
        lv_subject_set_int(&subjects.peak_lo, 30);
        lv_subject_set_int(&subjects.peak, 62);
        CHECK(model.sample().peak_lo_pct == 0);
        CHECK(model.sample().peak_pct == 62);
        CHECK(changes == 1);
    }
}
