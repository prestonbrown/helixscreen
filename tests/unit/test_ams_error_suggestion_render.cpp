// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_error_suggestion_render.cpp
 * @brief AmsError::suggestion reaches the screen.
 */

#include "ui_error_reporting.h"

#include "../helix_test_fixture.h"
#include "../ui_test_utils.h"
#include "ams_error.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsError;
using helix::AmsErrorHelper;
using helix::AmsResult;

namespace {

struct AmsErrorRenderFixture : public HelixTestFixture {
    AmsErrorRenderFixture() {
        helix::ui::set_test_notification_error_hook(
            [this](const std::string& msg) { errors.push_back(msg); });
        helix::ui::set_test_notification_warning_hook(
            [this](const std::string& msg) { warnings.push_back(msg); });
    }

    ~AmsErrorRenderFixture() override {
        helix::ui::set_test_notification_error_hook(nullptr);
        helix::ui::set_test_notification_warning_hook(nullptr);
    }

    std::vector<std::string> errors;
    std::vector<std::string> warnings;
};

} // namespace

TEST_CASE_METHOD(AmsErrorRenderFixture, "a rendered AmsError carries its suggestion",
                 "[ams][error-render]") {
    struct Row {
        const char* name;
        AmsError err;
        bool warning;
        const char* context;
        const char* message;
        const char* suggestion;
    };
    const Row rows[] = {
        {"error", AmsErrorHelper::print_active(false, true), false, nullptr,
         "Cannot run filament operation while printing",
         "Pause the print first, then load, unload, or change filament"},
        // The pre-guards refuse before dispatching and report at warning severity.
        {"warning", AmsErrorHelper::print_active(false, true), true, nullptr,
         "Cannot run filament operation while printing", "Pause the print first"},
        // A context word names the operation; it prefixes the message only.
        {"context word", AmsErrorHelper::command_failed("AMS_HOME", "timeout"), false,
         "Home failed", "Home failed: Command failed", "Check Klipper console for details"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        errors.clear();
        warnings.clear();
        if (row.warning) {
            helix::ui::notify_ams_warning(row.err, row.context);
        } else {
            helix::ui::notify_ams_error(row.err, row.context);
        }
        const auto& shown = row.warning ? warnings : errors;
        CHECK((row.warning ? errors : warnings).empty());
        REQUIRE(shown.size() == 1);
        CHECK(shown[0].find(row.message) != std::string::npos);
        CHECK(shown[0].find(row.suggestion) != std::string::npos);
        CHECK(shown[0].find("Home failed: Check Klipper") == std::string::npos);
    }
}

TEST_CASE_METHOD(AmsErrorRenderFixture, "an empty AmsError still says something",
                 "[ams][error-render]") {
    // A backend that populated neither user-facing field must not produce a
    // blank toast; the result name is the floor.
    helix::ui::notify_ams_error(AmsError(AmsResult::TIMEOUT));

    REQUIRE(errors.size() == 1);
    CHECK(errors[0] == "Timeout");
}

TEST_CASE_METHOD(AmsErrorRenderFixture, "a successful AmsError reports nothing",
                 "[ams][error-render]") {
    helix::ui::notify_ams_error(AmsErrorHelper::success());
    helix::ui::notify_ams_warning(AmsErrorHelper::success());

    CHECK(errors.empty());
    CHECK(warnings.empty());
}

// display_text(): the flattened form, for boundaries that carry one string

TEST_CASE("AmsError::display_text joins both user-facing halves", "[ams][error-render]") {
    SECTION("both present") {
        const AmsError err(AmsResult::UNLOAD_FAILED, "tech", "Failed to unload filament",
                           "Check extruder temperature and try again");
        const std::string text = err.display_text();
        CHECK(text.find("Failed to unload filament") != std::string::npos);
        CHECK(text.find("Check extruder temperature and try again") != std::string::npos);
    }
    SECTION("suggestion only") {
        const AmsError err(AmsResult::UNLOAD_FAILED, "tech", "", "Retry the unload");
        CHECK(err.display_text() == "Retry the unload");
    }
    SECTION("message only") {
        const AmsError err(AmsResult::UNLOAD_FAILED, "tech", "Failed to unload filament");
        CHECK(err.display_text() == "Failed to unload filament");
    }
    SECTION("neither: the result name is the floor") {
        CHECK(AmsError(AmsResult::FILAMENT_JAM).display_text() == "Filament Jam");
    }
}
