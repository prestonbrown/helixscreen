// SPDX-License-Identifier: GPL-3.0-or-later

// update_version_text is a subject string, so nothing re-translates it the way
// LVGL re-translates a label: it has to be re-rendered from the last check's
// result when the language changes (prestonbrown/helixscreen#1023).

#include "../lvgl_test_fixture.h"
#include "../test_helpers/update_checker_test_access.h"
#include "core/update_queue.h"
#include "system/update_checker.h"
#include "system_settings_manager.h"
#include "version.h"

#include <spdlog/fmt/fmt.h>

#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::SystemSettingsManager;

namespace {

std::string version_text(UpdateChecker& c) {
    return lv_subject_get_string(c.version_text_subject());
}

void land(UpdateChecker& c, UpdateChecker::Status status,
          std::optional<UpdateChecker::ReleaseInfo> info = std::nullopt,
          const std::string& error = "") {
    UpdateCheckerTestAccess::report_result(c, status, std::move(info), error);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

UpdateChecker::ReleaseInfo release(const std::string& version, bool downgrade = false) {
    UpdateChecker::ReleaseInfo info;
    info.version = version;
    info.is_downgrade = downgrade;
    return info;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "update_version_text follows a runtime language change",
                 "[update_checker][subjects][i18n]") {
    struct Row {
        std::optional<UpdateChecker::Status> status; // empty = no check yet
        std::optional<UpdateChecker::ReleaseInfo> info;
        const char* error;
        std::string english;
        std::string german;
    };
    const std::string installed = fmt::format("Version {}", HELIX_VERSION);
    using Status = UpdateChecker::Status;
    const auto row = GENERATE_COPY(values<Row>({
        {std::nullopt, std::nullopt, "", installed, installed},
        {Status::UpToDate, std::nullopt, "", "Up to date", "Aktuell"},
        {Status::UpdateAvailable, release("9.9.9"), "", "v9.9.9 available", "v9.9.9 verfügbar"},
        {Status::UpdateAvailable, release("1.0.0", true), "", "Switch to v1.0.0",
         "Zu v1.0.0 wechseln"},
        {Status::Error, std::nullopt, "timeout", "Error: timeout", "Fehler: timeout"},
    }));
    CAPTURE(row.english);

    auto& checker = UpdateChecker::instance();
    checker.clear_cache();
    checker.init();
    auto& settings = SystemSettingsManager::instance();
    settings.init_subjects();
    settings.set_language("en");

    if (row.status) {
        land(checker, *row.status, row.info, row.error);
        REQUIRE(version_text(checker) == row.english);
    }
    settings.set_language("de");
    CHECK(version_text(checker) == row.german);

    settings.set_language("en");
    checker.clear_cache();
    checker.shutdown();
}
