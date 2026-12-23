// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_notification_threshold.cpp
 * @brief The minimum toast severity setting (#1213). Suppressed toasts still go to history.
 */

#include "ui_toast_manager.h"

#include "../helix_test_fixture.h"
#include "../ui_test_utils.h"
#include "core/notification_threshold.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// Severity ints mirror the ToastSeverity enum ordering
// (INFO=0, SUCCESS=1, WARNING=2, ERROR=3) - see core/toast_severity.h.
namespace {
constexpr int INFO = 0;
constexpr int SUCCESS = 1;
constexpr int WARNING = 2;
constexpr int kErrorSev = 3;
} // namespace

TEST_CASE("The setting index picks which severities raise a toast", "[notifications][1213]") {
    using helix::ui::notifications::min_toast_severity_for_index;
    using helix::ui::notifications::severity_meets_threshold;
    struct Row {
        int index, minimum;
        bool shows[4]; // INFO, SUCCESS, WARNING, ERROR
    };
    const Row rows[] = {
        {0, INFO, {true, true, true, true}},         // "All"
        {1, WARNING, {false, false, true, true}},    // "Warnings & errors"
        {2, kErrorSev, {false, false, false, true}}, // "Errors only"
        {-1, INFO, {true, true, true, true}},        // unknown values fall back to "All":
        {3, INFO, {true, true, true, true}},         // swallowing an error is worse than
        {99, INFO, {true, true, true, true}},        // showing one too many
    };
    for (const Row& row : rows) {
        CAPTURE(row.index);
        CHECK(min_toast_severity_for_index(row.index) == row.minimum);
        for (int sev : {INFO, SUCCESS, WARNING, kErrorSev}) {
            CAPTURE(sev);
            CHECK(severity_meets_threshold(sev, row.index) == row.shows[sev]);
        }
    }
}

TEST_CASE_METHOD(HelixTestFixture, "transient success toast honours init and the minimum severity",
                 "[notifications][1213]") {
    using helix::ui::notifications::set_min_toast_severity_cache;
    using helix::ui::notifications::show_transient_success;

    std::vector<std::pair<ToastSeverity, std::string>> shown;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity sev, const std::string& msg, uint32_t) { shown.push_back({sev, msg}); });
    auto& toasts = ToastManager::instance();
    const bool was_initialized = toasts.is_initialized();

    SECTION("All shows it as a success toast") {
        toasts.init();
        set_min_toast_severity_cache(0);
        show_transient_success("Connection restored", 3000);
        REQUIRE(shown.size() == 1);
        CHECK(shown[0].first == ToastSeverity::SUCCESS);
        CHECK(shown[0].second == "Connection restored");
    }
    SECTION("Warnings and up suppresses it") {
        toasts.init();
        for (int index : {1, 2}) {
            set_min_toast_severity_cache(index);
            show_transient_success("Connection restored", 3000);
        }
        CHECK(shown.empty());
    }
    SECTION("Before ToastManager init it does nothing") {
        toasts.deinit_subjects();
        set_min_toast_severity_cache(0);
        show_transient_success("Connection restored", 3000);
        CHECK(shown.empty());
    }

    set_min_toast_severity_cache(0);
    if (was_initialized) {
        toasts.init();
    } else {
        toasts.deinit_subjects();
    }
    helix::ui::set_test_toast_hook(nullptr);
}
