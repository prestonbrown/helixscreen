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

TEST_CASE_METHOD(LVGLTestFixture, "SystemSettingsManager: defaults, clamping and subjects",
                 "[system_settings]") {
    Config::get_instance();
    auto& mgr = SystemSettingsManager::instance();
    mgr.init_subjects();

    CHECK(mgr.get_language() == "en");
    CHECK(mgr.get_language_index() == 0);
    CHECK(lv_subject_get_int(mgr.subject_language()) == 0);
    CHECK(mgr.get_update_channel() == 0);
    CHECK_FALSE(mgr.get_telemetry_enabled());

    struct Channel {
        int set;
        int stored;
    };
    for (const Channel row : {Channel{1, 1}, {2, 2}, {-1, 0}, {99, 2}, {0, 0}}) {
        CAPTURE(row.set);
        mgr.set_update_channel(row.set);
        CHECK(mgr.get_update_channel() == row.stored);
        CHECK(lv_subject_get_int(mgr.subject_update_channel()) == row.stored);
    }
    for (const bool on : {true, false}) {
        CAPTURE(on);
        mgr.set_telemetry_enabled(on);
        CHECK(mgr.get_telemetry_enabled() == on);
        CHECK(lv_subject_get_int(mgr.subject_telemetry_enabled()) == (on ? 1 : 0));
    }

    mgr.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "SystemSettingsManager: language codes, indexes and names",
                 "[system_settings]") {
    // Each option sits at its code's index: a regional variant is named in its own words.
    const std::string opts = SystemSettingsManager::get_language_options();
    std::vector<std::string> names;
    for (size_t pos = 0, end; pos <= opts.size(); pos = end + 1) {
        end = std::min(opts.find('\n', pos), opts.size());
        names.push_back(opts.substr(pos, end - pos));
    }

    struct Language {
        const char* code;
        const char* name; // nullptr: not pinned
    };
    const Language table[] = {{"en", "English"}, {"en-GB", "English (UK)"}, {"de", "Deutsch"},
                              {"fr", nullptr},   {"es", nullptr},           {"ru", nullptr},
                              {"pt", nullptr},   {"it", nullptr},           {"pl", "Polski"},
                              {"tr", "Türkçe"},  {"nl", "Nederlands"},      {"zh", nullptr},
                              {"ja", "日本語"},  {"ko", "한국어"}};
    int index = 0;
    for (const auto& row : table) {
        CAPTURE(row.code);
        CHECK(SystemSettingsManager::language_index_to_code(index) == row.code);
        CHECK(SystemSettingsManager::language_code_to_index(row.code) == index);
        if (row.name) {
            CHECK(names.at(index) == row.name);
        }
        ++index;
    }
    CHECK(SystemSettingsManager::language_index_to_code(-1) == "en");
    CHECK(SystemSettingsManager::language_index_to_code(99) == "en");
    CHECK(SystemSettingsManager::language_code_to_index("xx") == 0);
    CHECK(SystemSettingsManager::language_code_to_index("") == 0);
}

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

TEST_CASE_METHOD(LVGLTestFixture, "SystemSettingsManager: declining the plugin install is saved",
                 "[system_settings]") {
    auto& mgr = SystemSettingsManager::instance();
    Config* config = Config::get_instance();
    const bool before = config->get<bool>("/plugin_install_declined", false);
    {
        ScopedConfigWriteCounter writes;
        mgr.set_plugin_install_declined();
        CHECK(mgr.get_plugin_install_declined());
        CHECK(writes.writes() == 1);
    }
    config->set<bool>("/plugin_install_declined", before);
}
