// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/scoped_config_write_counter.h"
#include "config.h"
#include "logging_init.h"
#include "system_settings_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// SystemSettingsManager Tests

// Log level subject

namespace {

// Put the logger in the shape a device runs in: persistent sinks at `level`,
// logger floor held at debug so the ring buffer keeps feeding the debug bundle.
void init_logging_at(spdlog::level::level_enum level) {
    helix::logging::LogConfig cfg;
    cfg.target = helix::logging::LogTarget::Console;
    cfg.enable_console = false;
    cfg.level = spdlog::level::info;
    helix::logging::init(cfg);
    helix::logging::set_runtime_level(level);
}

// The log-level case runs logging::init() in a forked child
// (helix::run_in_forked_child): init() replaces the process default logger,
// which the process-lifetime worker pools read without a lock whenever they
// log, and a child has no thread but the caller.

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "SystemSettingsManager log level: a saved value, else the sinks'",
                 "[system_settings][subprocess]") {
    // Index 0 is warn (what the sinks run at), 3 is trace (a saved choice outranks them).
    struct Row {
        const char* saved;
        const char* index;
    };
    for (const Row row : {Row{"", "0"}, {"trace", "3"}}) {
        CAPTURE(row.saved);
        const auto child = helix::run_in_forked_child([&row] {
            init_logging_at(spdlog::level::warn);

            Config::get_instance()->set<std::string>("/log_level", row.saved);

            SystemSettingsManager::instance().deinit_subjects();
            SystemSettingsManager::instance().init_subjects();

            return helix::ForkedValues{
                {"logger_level", std::to_string(spdlog::get_level())},
                {"effective", std::to_string(helix::logging::effective_log_level())},
                {"index", std::to_string(SystemSettingsManager::instance().get_log_level_index())}};
        });
        INFO(child.note);
        REQUIRE(child.ok);

        // The logger floor is debug (the ring buffer's), so anything reading
        // spdlog::get_level() sees "debug" on a device whose sinks are at warn.
        REQUIRE(child.value("logger_level") == std::to_string(spdlog::level::debug));
        REQUIRE(child.value("effective") == std::to_string(spdlog::level::warn));
        CHECK(child.value("index") == row.index);
    }
}
