// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "config.h"
#include "core/notification_threshold.h"
#include "safety_settings_manager.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLTestFixture, "SafetySettingsManager default values after init",
                 "[safety_settings]") {
    // ERASE the sections rather than pre-seed them: a seeded key is read straight back and
    // the compiled-in fallbacks never run. Erasing also keeps this independent of the
    // set/get case, which persists into the same Config singleton.
    auto& config_data = ConfigTestAccess::data(*Config::get_instance());
    config_data.erase("safety");
    config_data.erase("notifications");

    auto& m = SafetySettingsManager::instance();
    m.deinit_subjects();
    m.init_subjects();

    CHECK(m.get_estop_require_confirmation());
    CHECK_FALSE(m.get_cancel_escalation_enabled());
    CHECK(m.get_cancel_escalation_timeout_seconds() == 30);
    CHECK(m.get_macro_require_confirmation());
    // Bypassing min_extrude_temp is opt-in, for macros that heat the nozzle (#978).
    CHECK_FALSE(m.get_allow_cold_extrude());
    CHECK(m.get_tool_change_require_confirmation());
    CHECK(m.get_motors_off_require_confirmation());
    CHECK(m.get_power_require_confirmation());
    CHECK(m.get_power_target() == PowerTarget::Ask);
    // "All": the gate suppresses nothing out of the box (#1213).
    CHECK(m.get_min_toast_severity() == 0);
    CHECK(helix::ui::notifications::get_min_toast_severity_cache() == 0);

    m.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "SafetySettingsManager set values read back everywhere",
                 "[safety_settings]") {
    using M = SafetySettingsManager;
    struct Row {
        const char* name;
        void (*set)(M&, int);
        int (*get)(M&);
        int (*shown)(M&); // what the UI or the toast gate reads
        int value;
        int stored;
        int expected_shown;
    };
    const auto set_estop = [](M& m, int v) { m.set_estop_require_confirmation(v != 0); };
    const auto get_estop = [](M& m) { return int(m.get_estop_require_confirmation()); };
    const auto estop = [](M& m) {
        return int(lv_subject_get_int(m.subject_estop_require_confirmation()));
    };
    const auto set_esc = [](M& m, int v) { m.set_cancel_escalation_enabled(v != 0); };
    const auto get_esc = [](M& m) { return int(m.get_cancel_escalation_enabled()); };
    const auto esc = [](M& m) {
        return int(lv_subject_get_int(m.subject_cancel_escalation_enabled()));
    };
    const auto set_cold = [](M& m, int v) { m.set_allow_cold_extrude(v != 0); };
    const auto get_cold = [](M& m) { return int(m.get_allow_cold_extrude()); };
    const auto cold = [](M& m) { return int(lv_subject_get_int(m.subject_allow_cold_extrude())); };
    const auto set_wait = [](M& m, int v) { m.set_cancel_escalation_timeout_seconds(v); };
    const auto get_wait = [](M& m) { return int(m.get_cancel_escalation_timeout_seconds()); };
    // The subject holds the dropdown index, not the seconds.
    const auto wait = [](M& m) {
        return int(lv_subject_get_int(m.subject_cancel_escalation_timeout()));
    };
    const auto set_toast = [](M& m, int v) { m.set_min_toast_severity(v); };
    const auto get_toast = [](M& m) { return int(m.get_min_toast_severity()); };
    const auto toast = [](M&) {
        return int(helix::ui::notifications::get_min_toast_severity_cache());
    };

    const Row rows[] = {
        {"estop on", set_estop, get_estop, estop, 1, 1, 1},
        {"estop off", set_estop, get_estop, estop, 0, 0, 0},
        {"escalation on", set_esc, get_esc, esc, 1, 1, 1},
        {"escalation off", set_esc, get_esc, esc, 0, 0, 0},
        {"cold extrude on", set_cold, get_cold, cold, 1, 1, 1},
        {"cold extrude off", set_cold, get_cold, cold, 0, 0, 0},
        {"wait 15", set_wait, get_wait, wait, 15, 15, 0},
        {"wait 30", set_wait, get_wait, wait, 30, 30, 1},
        {"wait 60", set_wait, get_wait, wait, 60, 60, 2},
        {"wait 120", set_wait, get_wait, wait, 120, 120, 3},
        // Other values snap up to the next bucket, and 120 is the last.
        {"wait 10", set_wait, get_wait, wait, 10, 15, 0},
        {"wait 20", set_wait, get_wait, wait, 20, 30, 1},
        {"wait 45", set_wait, get_wait, wait, 45, 60, 2},
        {"wait 90", set_wait, get_wait, wait, 90, 120, 3},
        {"wait 200", set_wait, get_wait, wait, 200, 120, 3},
        {"toast level 2", set_toast, get_toast, toast, 2, 2, 2},
        {"toast level 1", set_toast, get_toast, toast, 1, 1, 1},
        {"toast level 0", set_toast, get_toast, toast, 0, 0, 0},
        // A corrupt value clamps to "All" rather than silently suppressing.
        {"toast level 7", set_toast, get_toast, toast, 7, 0, 0},
    };

    auto& m = SafetySettingsManager::instance();
    Config::get_instance();
    m.init_subjects();
    for (const Row& row : rows) {
        INFO(row.name);
        row.set(m, row.value);
        CHECK(row.get(m) == row.stored);
        CHECK(row.shown(m) == row.expected_shown);
    }
    m.deinit_subjects();
}
