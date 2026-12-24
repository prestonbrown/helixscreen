// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "ui/ui_widget_helpers.h"

#include <csignal>
#include <cstdio>
#include <sys/wait.h>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using helix::ui::find_required;

namespace {

/// Strict checks off for the scope; the fixture turns them on for every test.
struct LenientChecks {
    LenientChecks() {
        helix::ui::set_strict_ui_checks(false);
    }
    ~LenientChecks() {
        helix::ui::set_strict_ui_checks(true);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "find_required logs a missing name once per owner and name",
                 "[find_required]") {
    LenientChecks lenient;
    helix::LogCapture log;

    CHECK(find_required(test_screen(), "fr_missing_a", "OwnerA") == nullptr);
    CHECK(find_required(test_screen(), "fr_missing_a", "OwnerA") == nullptr);
    CHECK(find_required(test_screen(), "fr_missing_a", "OwnerB") == nullptr);

    CHECK(log.count_containing("[OwnerA] required widget 'fr_missing_a'") == 1);
    CHECK(log.count_containing("[OwnerB] required widget 'fr_missing_a'") == 1);
}
